# iosroot.img offline chain status (2026-11-30)

## DONE
- userdata-root.img built: 9,382,658,048 B (8.74 GiB) at out/wuji/ipados-17.7.11-21H461/wuji/userdata/
  OS 6,077,580,800 B @0x100000 sha256 e5634d04a8ac35f024845f583394e0a35deb26a04cb0c00286a8674e25a9a4f2
  SystemOS 3,303,014,400 B @0x16a600000 sha256 b4908cde41d23e6bc05e6af51a2c9eeb00cf0f863a6a18b1600c96a3fd70414f
  layout identical to pudding GEOMETRY (same 21H461 IPSW).
- tools/pinfile: static aarch64 ELF (F2FS_IOC_SET_PIN_FILE + FIEMAP JSON extents export), host-verified compile.
  NOT run on device - nothing flashed or pushed.

## REMAINING (next round, all offline-capable)
1. make-root-policies.py --window OS=<os-image>:<uuid> --window SystemOS=<systemos-image>:<uuid>
   (volume UUIDs extracted from the APFS superblocks of the two windows inside userdata-root.img;
   pudding gen-pudding-verified-root.py shows the extraction+validation contract)
2. host verification (VerifiedRoot tests/check.py) then gen-wuji-verified-root.py -> wuji_verified_root_data.h
3. on-device step (LATER, with user present): copy image to /data/local/tmp/iosroot.img, run pinfile pin,
   pinfile extents > json -> regenerate scripts/wuji_ufs_extents.h replacing MOCK_EXTENTS.

## COMPLETED 2026-11-30 (offline steps 1+2 done)
- Volume UUIDs extracted and cross-validated against pudding signed prefixes (same IPSW):
  OS 04769D26-2CA0-4825-B443-E2E5F88300F2, SystemOS 8846FE78-2910-4297-AF97-D59BB6F8FC16.
- make-root-policies.py ran on WSL2 after two Linux host fixes: VerifiedRoot tests/check.py
  (cc -shared -fPIC .so instead of xcrun -dynamiclib) + UNIXNU_SDKROOT fakeroot env.
- REAL RSA-signed root policies, host C verification: OS all 1,483,785 blocks PASS,
  SystemOS all 806,400 blocks PASS.
- scripts/wuji_verified_root_data.h generated with the wuji owner key: 544-byte prefixes,
  envelope sha384s, geometry (raw_base in BYTES), WUJI_VR_SOURCE_BYTES 9382658048.
- scripts/wuji_ufs_extents.h mock updated to the real image size (2290688 blocks);
  still MOCK_EXTENTS until the on-device FIEMAP export.
- 0002-wuji-ufs-driver.patch regenerated embedding everything; the driver installation is now
  durable across patch-series changes (no more patch-wuji-ufs.py manual step).
- final kernel.macho 51,163,136 B sha256 71992b54c3ab5009c91fb17e375c0dea372d0734076b3ed458747a779d790291
  (79 display + 29 ufs + 15 verified-root symbols).
- Data seed: macOS-only (hdiutil APFS); cannot build on WSL2. Compressed-size headroom noted.

## M3 boot 1 fix (2026-11-30 23:50)
Device reached manifest ok then panicked: "vr: crypto not ready" -> IOFindBSDRoot err 88 (EAUTH).
Cause: offline stub wuji_owner_crypto_ready() { return 0; }.
Fix: strong definition checking g_crypto_funcs and every member the SHA256/SHA384/RSA wrappers
dereference (ccdigest_init/update, ccsha256_di, ccsha384_di, ccrsa_make_pub_fn, ccrsa_verify_pkcs1v15_fn),
logs the first missing member, never latches true. tests/test_wuji_crypto_ready.c 13/13.
Milestone logs added: vr authenticate begin / both windows authenticated / root apfs container /
wujiufs0 published / handing to vfs_mountroot.
Known not-yet-wired: wuji_ufs_mount_cryptex has no caller (SystemOS cryptex not mounted, dyld cache
expected missing later); no boot-manifest-hash in /chosen (vermeer/sirius saw mount exit 66 without it).

## M3-r2 (2026-12-01 00:40): root mounted, rootauth gate
Device: both windows authenticated (OS 531.8 s, SystemOS 287.5 s), log write/sync/readback ok,
BSD root wujiufs0 major 3 minor 0, then "rootvp not authenticated after mounting".
Fix A: wuji_ufs_root_authorized(dev) = ready && major==bmajor && minor==0 && win[0].valid &&
wuji_vr[0].authenticated && generation==1. bsd_init (only when XNU_OWNER_ROOT_TRUST is off):
on autherr, accept iff mount read-only && vfs_devvp present && devvp rdev == rootdev && authorized.
vfs_mountroot sets mnt_devvp = rootvp and the root mount starts MNT_RDONLY, so devvp is not NULL there.
Prints "wuji: rootauth apple_err=.. ro=.. devvp=.. dev=.. rootdev=.." then accepted/refused.
Fix B: poll quantum 2000 isb -> 16 (loop bound x125, same budget); per-command descriptor clear
of the used bytes only; read/sha256 ms breakdown + 1 GiB progress; opt-in wuji_ufs_dma=1 for the
128 KiB kernel bank (default unchanged: firmware list, 8 KiB/command).
Tests: 71/71 (GPT 16, plan A 30, crypto 13, root binding 12).

## M3-r4 (2026-12-01 01:40): the real ENOEXEC cause and the APFS installation
Device evidence: rootauth apple_err=45 (ENOTSUP, mockfs) not 80. Root cause confirmed: the
prelinked com.apple.filesystems.apfs kext accepts only IOKit IOMedia and refused the BSD bdevsw
wujiufs0; vfs_mountroot fell through to mockfs, which maps /sbin/launchd to raw NXSB bytes ->
exec_mach_imgact -1 -> ENOEXEC.
Fixes: 0004-wuji-bsd-apfs.patch installs the BSD read-only APFS reader (pudding vendor, renamed)
before mockfs in vfstable; rootauth hardened with fstype == apfs requirement; SystemOS cryptex
(wujiufs1) prelaunch mount hook in bsd_init (log-and-continue); boot-manifest publisher in
IOKitBSDInit.cpp (ungated wuji port); owner bridges in wuji_ufs.c (volume_device, manifest_sha384,
root_authorized). dma=1 is the default in kernel_args. 66/66 patches apply on exact pipeline
replication; kernel links with 186 apfs + 30 wuji_ufs symbols.

## M3-r5 (2026-12-01 08:25): shared cache carrier
Device: dyld opened and read the full dyld_shared_cache_arm64 (22K io ops) but launchd blocked by
shared_region: not on process' root volume nor preboot volume. Fixes: wuji_shared_cache_carrier in
bsd/vm/vm_unix.c (ungated, strict binding: readonly apfs mounts, root==wujiufs0, cache==wujiufs1,
authenticated parent dir, VR-authorized root; accept/refuse stage diagnostics); mp->mnt_devvp bound
in vendor apfs_mount success path via vnode_setmountedon accessor (v_specflags is vnode-internal);
uuid case-insensitive bridges verified both directions; io tick throttle 1K -> 16K prints.

## M3-r7 prep (2026-12-01 09:40): writable /private/var bootstrap
Device r6 reached launchd main(); only EROFS(30) blocks remained. Fixes:
- com.apple.filesystems.tmpfs added to prelink roots (31 modules in closure now), wuji_tmpfs_load.cpp
  loads it with OSKext::loadKextWithIdentifier.
- wuji_var.c: tmpfs mounted writable over /private/var inside load_init_program (scratch-memory
  mount ABI since the kext copyin()s args), lower readonly tree copied across by vnode-relative
  traversal (coverage-proof), required dirs created, 9 binary seed plists written
  (purplebuddy skip-setup, springboard watchdogs off, migration 21H461, CA framebuffer compat).
- vendor apfs APFSSYNTH prints reduced to hits; carrier accept printed once; no-lc=1 in args
  (launch constraints skip for the daemon chain).

## M3-r7b fix (2026-12-01 09:57): restore BSD APFS registration in 0004-wuji-bsd-apfs.patch
Device r7 (b889852) fell back to `fstype=mockfs` and failed `rootauth` because regenerating
`patches/xnu/0004-wuji-bsd-apfs.patch` in r7 dropped the four XNU integration hunks
(`bsd/conf/Makefile.arm64`, `bsd/conf/files`, `bsd/vfs/vfs_conf.c`, `config/MASTER`), leaving
`apfs_mountroot` uncompiled and unregistered in `_vfstbllist`; `scripts/vendor/apfs/apfs_vnops.c`
also had an unescaped literal newline in the hit-only `APFSSYNTH` `printf`. Fixed the `printf`,
regenerated `0004-wuji-bsd-apfs.patch` cleanly via `patch-wuji-apfs.py` against the post-0002 tree,
forced rebuild of `vfs_conf.o` and all 7 `apfs_*.o`, verified `_apfs_mountroot` in `vfs_conf.o`
and `kernel.macho` with `_vfstbllist` referencing `_apfs_mountroot` strictly before `_mockfs_mountroot`,
re-applied `patch-wuji-amfi-nopmgr.py`, and rebuilt `payload.img` with trustcache and all r7
writable `/private/var` tmpfs changes preserved.

## M3-r7c fix (2026-12-01 10:13): fix wuji_var dirent ABI, >8 KiB copy offset, mkdir_p, and /private/tmp tmpfs
Device r7b (780a137) restored BSD APFS + SystemOS and loaded/mounted original com.apple.filesystems.tmpfs
writable on /private/var on the first try, but `wuji_var_copy_children` read `entries=0` due to hardcoded
dirent offsets (+8/+11/+12) mismatching kernel 32-bit `ino_t` `struct dirent` (+4/+6/+7/+8 from
`apfs_vnop_readdir_one`), and nested `mkdir` failed ENOENT(2) without intermediate parents. Fixes:
- Parse `VNOP_READDIR` output via `<sys/dirent.h>` `struct dirent` + `offsetof(struct dirent, d_name)` with
  explicit error/empty/bad-record diagnostics.
- Fix `wuji_var_copy_file` to pass `write_off` (accumulating `got`) to `vn_rdwr(UIO_WRITE, ...)` instead of
  literal `0`, and heap-allocate the 8 KiB copy buffer with `kalloc_data`.
- Add `wuji_mkdir_p` for all 14 required dirs, copied subdirs, and 9 seed plist parent chains, and fix
  `nameidone(&nd)` / `vnode_put(nd.ni_vp)` cleanup in `wuji_var_mkdir` / `wuji_var_symlink`.
- Mount a 64 MiB writable `tmpfs` (mode `01777`) on `/private/tmp` when present on a read-only mount so
  `/tmp -> private/tmp` is writable too.

## M3-r7d fix (2026-12-01 10:23): non-recursive BFS worklist + heap scratch in wuji_var.c
Device r7c (3071653) fixed dirent parsing and descended into `/private/var/preferences/Logging/...`,
then hit `Invalid kernel stack pointer (probable overflow)` on the 16 KiB kernel stack at depth 3-4
due to recursive `wuji_var_copy_children` stack frames (`child_dst`, `target`, `mkdir_buf`, `nameidata`).
Fixes:
- Replaced recursion with a heap-allocated BFS FIFO worklist (`struct wuji_dir_item`) with explicit
  vnode/memory ownership (`own_vp`) and drain cleanup on all paths.
- Moved all buffers >= 128 B (`readdir_buf[4096]`, `copy_buf[8192]`, `name_buf`, `child_dst`,
  `link_target`, `mkdir_buf`, `parent_buf`, `path_buf`, `struct nameidata`, `struct vnode_attr`) into
  one heap-allocated `struct wuji_var_scratch` context; disassembly confirms peak `wuji_var.o` stack
  is <= 544 B (sum of all 4 functions in `wuji_var.o` is 704 B).
- Removed noisy per-empty-dir logs; emit one summary line `wuji: var copy done dirs=%u files=%u links=%u`
  (while keeping error logs on non-zero `VNOP_READDIR` / bad dirent records).

## M3-r8 bring-up (2026-12-01 10:57): watchdogd+lite policy, real NativeLegacyDisplay + AppleKeyStoreState
Device r7d (29d4ba2) passed UMD_INIT/dirs_cleaner/mount-phase-1/data-protection/tzinit and launched
100+ iPadOS 17.7.11 daemons up to PID 107 before hitting `watchdogd[107] exited` + 518 MiB coredump
ENOSPC on `/private/var/cores`. r8 changes:
- Added `/private/var/db/com.apple.xpc.launchd/disabled.plist` (`com.apple.watchdogd` + 29 `lite_jobs`)
  and 0-byte `disabled.migrated` marker to `wuji_var_seed_plists.h`; removed `cores` dir creation and
  skipped copying `cores` in `wuji_var.c`; reduced noisy alias/OS lookup prints in `wuji_ufs.c.txt` and
  `apfs_vnops.c` to once-only.
- Fixed `scripts/macho_late_init.py` (`n_type` offset +4, `LC_DYSYMTAB` local/extdef swap & relocation
  remap, full `__mod_init_func` neutralization) so zero late-init constructors leak into
  `__DATA_CONST,__mod_init_func`.
- Added real board probes `scripts/wuji_legacy_display_probe.cpp` and `scripts/wuji_keystore.cpp`,
  trimmed `scripts/wuji_display_stubs.c` to Adreno/DPU weak stubs only, and updated
  `scripts/build-gop-legacy-display.py` + `board.toml` to bundle `NativeLegacyDisplay.late.o`,
  `original-bindings.o`, `NativeGOPPresenter.late.o`, `wuji_legacy_display_probe.o`,
  `NativeKeyStoreEvents.late.o`, `wuji_keystore.o`, and `wuji_display_stubs.o` into
  `libNativeLegacyDisplay.late.a`.
- Updated `board.toml` default `kernel_args` with full `offline-mobile-graphics-*` / `offline-legacy-*`
  (phase=4, unit-scale=2, cpu-present=1) and `aks=1 aks-sls=3` (retaining `vc-text=1`).

## M3-r9 bring-up (2026-12-01 11:32): /private/var UID/GID preservation + UI/fb/AKS probes + vsync=60
Device r8 (129ff67) & r8-vsync reached `Early boot complete` and painted the Apple Logo on the
1600x2560 OLED (`IOMobileFramebufferUserClient` + 16,384,000 B frame copy), then stayed on the
Apple Logo. r9 fixes the primary SpringBoard blocker and adds lightweight live diagnostics:
- `scripts/wuji_var.c`: preserve `va_uid`/`va_gid`/`va_mode` via `vnode_getattr` + `vnode_setattr`
  across every copied dir, file, and symlink in `wuji_var_copy_tree()`; explicitly set `501:501`
  (`mobile:mobile`) on `/private/var/mobile`, `mobile/tmp` (`0777`), `mobile/Library`,
  `mobile/Library/Preferences`, and all `mobile/*` seed plists; ensure `containers/Data/Application`,
  `containers/Temp` (`01777`), `/private/var/tmp` (`01777`), `/private/tmp` (`01777`), and print
  lower/final `mobile_uid`/`mobile_gid`.
- Added 8-process `ui-exec` / `ui-exit` hooks (`SpringBoard`, `backboardd`, `runningboardd`, `lsd`,
  `keybagd`, `containermanagerd`, `installd`, `PosterBoard`) in `kern_exec.c` / `kern_exit.c` (with
  exit reason `ns`/`code`), plus one-shot VSYNC active (`wuji: fb: vsync active`), milestone frame
  counts (`#1,2,3,5,10,20,50`), and `wuji: aks: first client open`.
- Added `vsync=60 vsync-fixed=1` to `board.toml` default `kernel_args` while retaining `vc-text=1`.

## M3-r10 bring-up (2026-12-01 12:15): tmpfs Data Protection emulation + lsd dirs + ui-exit desc/lookup dump
Device r9 (f0bdee8) reached `Early boot complete`, kept `backboardd` (pid=55, uid=501) alive, and
streamed continuous 60 Hz frames (`wuji: fb: frame #1/#2/#3/#5 status=0x0 bytes=16384000`), while
the UI probe isolated the desktop stall to `lsd` (uid=501) looping in `SIGABRT` (`ns=2 code=0x6`)
and `remindd` crashing repeatedly. r10 changes:
- `bsd/vfs/kpi_vfs.c` (in `patches/xnu/0002-wuji-ufs-driver.patch`): emulate Data Protection class
  (`va_dataprotect_class`) on writable mounts without `MNT_CPROTECT` (`/private/var` and
  `/private/tmp` tmpfs) across `VNOP_COMPOUND_OPEN`, `VNOP_CREATE`, `VNOP_MKDIR`,
  `VNOP_COMPOUND_MKDIR`, `VNOP_GETATTR`, and `VNOP_SETATTR`, persisting requested classes in native
  xattr `"com.unixnu.dataprotect-class"` (`XATTR_NOSECURITY | XATTR_NODEFAULT`) and defaulting
  unset files/dirs to `PROTECTION_CLASS_D` (4) instead of returning `ENOTSUP (45)`.
- `scripts/wuji_var.c`: pre-create `lsd` required dirs with explicit ownership/modes:
  `mobile/Library/Caches` (`501:501` `0755`), `mobile/Containers`, `mobile/Containers/Data`,
  `mobile/Containers/Data/InternalDaemon` (`501:501` `0755`), `containers/Data/InternalDaemon`
  (`0:0` `0755`), and `db/lsd` (`0:0` `0755`).
- `bsd/kern/kern_exit.c` & `scripts/wuji_var.c`: move `wuji_trace_ui_exit` into `proc_prepareexit()`
  and print `exit_reason_get_string_desc(p->p_exit_reason)` (`desc=%s`); on first abnormal exit of
  `lsd` or `SpringBoard`, dump up to 12 `'L'` failed lookup entries from `native_lookup_log`; add
  `remindd` exec/exit tracing capped at 2 prints each.
- `scripts/wuji_legacy_display_probe.cpp`: emit one-line AKS + VSYNC runtime summary
  (`wuji: status aks_stage=... aks_opens=... aks_calls=... vsync_hz=... vsync_start=... vsync_arm=... vsync_sent=...`)
  on frames `#1` and `#5`.

## M3-r11 bring-up (2026-12-01 12:47): SystemOS MNT_UNION on '/', dyld_flags=8, -no_slto_panic
Device r10 (7f7b142) proved `AppleKeyStoreState` (`aks_stage=3 aks_opens=62 aks_calls=336`) and
60 Hz display presentation (`vsync_hz=60 vsync_start=1`, frames `#1..#5`), while the `ui-exit`
description probe identified the exact root cause of `remindd`/`lsd`/`cloudd` `SIGABRT` loops:
`dlopen(/usr/lib/libobjc-trampolines.dylib, 0x0106): no such file, not in dyld cache` because
`SystemOS` (`wujiufs1`) was not yet union-mounted over `/`. r11 completes the final 3 prerequisites:
- `scripts/wuji_ufs.c.txt` (`patches/xnu/0002-wuji-ufs-driver.patch`): after `/private/preboot`
  mount, `/chosen/boot-manifest-hash` publication, and `/System/Cryptexes/OS` alias setup (and
  before `wuji_var_prepare()`), union-mount `/dev/wujiufs1` onto `/` with `MNT_RDONLY | MNT_UNION`
  via `kernel_mount("apfs", NULLVP, NULLVP, "/", "/dev/wujiufs1", ...)`, disable the legacy
  `com.apple.dyld` alias once union is active, set `dyld_flags |= 8` +
  `commpage_update_dyld_flags(dyld_flags)` after verifying both base OS (`wujiufs0`) and SystemOS
  (`wujiufs1`) via `VerifiedRoot`, and run 4 live probes (`libobjc-trampolines.dylib`,
  `dyld_shared_cache_arm64`, `WebContentExtension.appex/Info.plist`, and `/private/var` lower
  penetration).
- `bsd/vm/vm_unix.c` (`patches/xnu/0002-wuji-ufs-driver.patch`): update `wuji_shared_cache_carrier()`
  to verify both the upper `MNT_UNION` `SystemOS` root and covered base OS root (`vfs_vnodecovered()`)
  and accept `expected_parent` at either `/System/Library/Caches/com.apple.dyld` or
  `/private/preboot/System/Library/Caches/com.apple.dyld` on authenticated read-only `wujiufs1` APFS.
- `scripts/vendor/apfs/apfs_vfsops.c` & `apfs_vnops.c` (`patches/xnu/0004-wuji-bsd-apfs.patch`):
  assign a unique `f_fsid` (`vfs_getnewfsid(mp)`) on shared APFS mounts (`/` union vs
  `/private/preboot`), and return `ENOENT` rather than `EROFS` on upper `MNT_UNION` `CREATE`/`RENAME`
  misses so VFS traverses to the lower OS layer first.
- `board.toml`: add `-no_slto_panic` to default iPadOS `payload.kernel_args`.

## M3-r12 bring-up (2026-12-01 13:17): lsd failing-syscall ring + SIGABRT user backtrace + frame #5 global snapshot
Device r11 (82fa32e) proved `MNT_UNION` works end-to-end: `remindd`, `cloudd`, `installd` (uid=33),
`backboardd`, `AppleKeyStore` (`aks_opens=63 aks_calls=312`), and `NativeLegacyDisplay` frames
`#1..#5` all ran cleanly without `libobjc-trampolines.dylib` failures; only `lsd` (uid=501) remained
in a `SIGABRT` loop (`sig=6 ns=2 code=0x6 desc=(none)`). r12 adds lightweight X-ray diagnostics:
- `bsd/dev/arm/systemcalls.c` & `scripts/wuji_var.c` (`patches/xnu/0002-wuji-ufs-driver.patch`):
  record the last 16 unique consecutive failing BSD syscalls (`#code:err`) for `lsd` across both
  `unix_syscall` and `unix_syscall_return` (zero overhead once dumped or for non-`lsd` procs).
- `scripts/wuji_var.c`: on `lsd`'s first `SIGABRT` (`sig == 6`), dump `wuji: lsd-syscalls: ...`,
  arm64 user registers + shared region load address (`wuji: lsd-bt: pc=... lr=... fp=... x0=... sr=...`),
  and a 6-frame `copyin` FP chain (`wuji: lsd-bt2: f0=... f5=...`).
- `scripts/wuji_ufs.c.txt`, `scripts/wuji_var.c`, and `scripts/wuji_legacy_display_probe.cpp`:
  export `r11` union probe results (`union_rc`, `libobjc_rc`, `dyld_rc`, `webext_rc`), `/private/var`
  copy counts (`dirs/files/links`), and an `allproc` snapshot (`total`, `sb`, `rb`, `cm`, `kb`, `bb`),
  printed once alongside `frame #5` (`wuji: r11-summary ...` and `wuji: procs ...`).

## M3-r13 bring-up (2026-12-01 14:21): tmpfs VNOP_RENAMEX fallback + complete /private/var container skeleton + containermanagerd diagnostics
Device r12 (0fe4536) confirmed `r11-summary union_rc=0 libobjc=0 dyld=0 webext=0 var=165/39/1`,
154 live processes (`sb=26 rb=27 cm=61 kb=45 bb=55`), and symbolicated `lsd`'s `SIGABRT` backtrace
to `___31-[_LSDefaults userContainerURL]_block_invoke + 0x2d8` (`CoreServices` `0x187d496c8: bl _abort`
after `container_query_get_single_result(class=10, flags=0x900000001)` returned `NULL` from
`containermanagerd` PID 61). r13 fixes the verified `tmpfs` VFS and `/private/var` container gaps
and adds `containermanagerd` / `usermanagerd` visibility:
- `bsd/vfs/kpi_vfs.c` (`patches/xnu/0002-wuji-ufs-driver.patch`): in `vn_rename()`, when
  `VNOP_RENAMEX` returns `ENOTSUP` on a writable mount (such as stock `tmpfs`, which implements
  `vnop_rename` but not `vnop_renamex`) and `!(flags & VFS_RENAME_SWAP)`, fall back to `VNOP_RENAME`
  (VFS has already enforced `VFS_RENAME_EXCL` `EEXIST` and `VFS_RENAME_NOFOLLOW_ANY` in
  `renameatx_internal`/`namei`, while preserving `ENOTSUP` for `VFS_RENAME_SWAP` so
  `MCMFileManager replaceItemAtDestinationURL:` takes its built-in fallback).
- `scripts/wuji_var.c` (`patches/xnu/0002-wuji-ufs-driver.patch`): complete the `/private/var`
  directory skeleton and POSIX ownership (`mobile 501:501`, `_installd 33:33`, `root 0:0`) matching
  `data.dbr` and `MCMManagedPathRegistry`/`MCMManagedUserPathRegistry` (`mobile/Containers/{Temp,Data/*,Shared/AppGroup}`,
  `mobile/Library/{MobileContainerManager,Caches/com.apple.containermanagerd,Application Support,Logs/CrashReporter,...}`,
  `root/Library/{MobileContainerManager,Caches/com.apple.containermanagerd}`, `containers/{Bundle/Application,Temp/*}`,
  `db/{Sandbox,lockdown,os_eligibility,eligibilityd,biome,diagnostics,...}`, `Keychains`, `installd`,
  `Managed Preferences/mobile`, `OOPJit/anchor`, `protected/trustd`, `buddy`, `datamigrator`, `folders`).
- `scripts/wuji_var.c` & `scripts/wuji_legacy_display_probe.cpp`: trace `usermanagerd` in UI exec/exit,
  record a 16-entry non-`ENOENT` failing-syscall ring for `containermanagerd` (`wuji: cm-syscalls:`),
  and print extended `wuji: procs total=... sb=... rb=... cm=... kb=... bb=... lsd=... um=...` +
  `wuji: status` at `frame #5`, `#10`, and `#20`.

## M3-r14 bring-up (2026-12-01 14:43): tmpfs APFSIOC_MAINTAIN_DIR_STATS compat, containers/Temp 0755, containermanagerd_system tracking & cm path probes
Device r13 (37fbd0d) confirmed `VNOP_RENAMEX` eliminated all `ENOTSUP (45)` from `containermanagerd`
and kept all core daemons + `usermanagerd` alive (`total=151 sb=26 rb=27 cm=61 kb=45 bb=55 lsd=185 um=81`),
while `wuji: cm-syscalls` captured `#242:25` (`fsctl -> ENOTTY`), `#10:1` (`unlink -> EPERM`), and
`enoent=85`. Offline analysis of `ContainerManagerCommon` (`.25`), `containermanagerd.plist`
FeatureFlags (`user_system_split=True`), and `com.apple.containermanagerd.system.plist` revealed
`APFSIOC_MAINTAIN_DIR_STATS (0xc1104a71)` in `enableFastDiskUsageForURL:`, sticky `01777` vs
`data.dbr` `0755` on `/private/var/containers/Temp`, and split `containermanagerd_system` daemon.
r14 applies:
- `bsd/vfs/vfs_syscalls.c` (`patches/xnu/0002-wuji-ufs-driver.patch`): treat
  `APFSIOC_MAINTAIN_DIR_STATS (0xc1104a71)` returning `ENOTTY` on writable non-`MNT_CPROTECT` mounts
  (`tmpfs /private/var`) as a harmless no-op (`error = 0`), and invoke zero-spam `containermanagerd` /
  `containermanagerd_system` path probes on failing `fsctl` (first 5), `EPERM`/`EACCES` `unlink`/`unlinkat`
  (first 5), and `/private/var/` or `/var/` `ENOENT` in `open`/`stat64`/`lstat64`/`mkdir` (deduped first 8).
- `scripts/wuji_var.c` (`patches/xnu/0002-wuji-ufs-driver.patch`): align `/private/var/containers/Temp`
  mode to `0755` (matching `data.dbr`), trace `containermanagerd_system` in UI exec/exit and
  `wuji: procs` (`cms=<pid>`), and implement static-buffered `wuji_cm_log_{fsctl,unlink,enoent}`
  (keeping `wuji_var.o` peak stack frame at 416 bytes).

## M3-r15 bring-up (2026-12-01 15:00): exact lsd container_error_t frame readout, cms-syscalls ring & deferred cm-enoent
Device r14 (ebcb096) confirmed `APFSIOC_MAINTAIN_DIR_STATS` compat eliminated `#242:25` (zero
`cm-fsctl` errors) and both `containermanagerd` (pid 61) and `containermanagerd_system` (pid 86)
are alive (`total=151 sb=26 rb=27 cm=61 cms=86 kb=45 bb=55 lsd=184 um=81`). Offline disassembly of
`CoreServices` `___31-[_LSDefaults userContainerURL]_block_invoke` (`0x187d49640..0x187d496c8`) and
`libsystem_c` `_abort` (`0x18f6486a0..0x18f6486ac`) verified that `_abort` spills `stp x20, x19` at
`[fp_abort - 16]` where `x20` holds `container_error_copy_unlocalized_description(err)` (`%llu→(%llu)
%s [at path [%s] with errno (%d) %s]`), and `MCMGlobalConfiguration::dispositionForContainerClass:forUser:`
confirmed `class=10` (`INTERNAL_DAEMON`) is served locally by `containermanagerd(61)`. r15 adds three
non-scrolling probes in `scripts/wuji_var.c` (`patches/xnu/0002-wuji-ufs-driver.patch`):
- `wuji: lsd-mcm-err:` on `lsd`'s first `SIGABRT`: reads `[fp_abort - 16]` (`x20`/`x19`) and safely
  `copyin`s 160 bytes from `*x20` (sanitizing bytes `0..15` so `free()` freelist NULs cannot truncate
  the remaining description/path/errno text).
- `wuji: cms-syscalls:` 16-slot non-`ENOENT` failing-syscall ring + `enoent` counter for
  `containermanagerd_system` (`cms`), printed on `lsd` first `SIGABRT` and `frame #5`.
- Deferred `wuji: cm-enoent[0..7]:` dump at `lsd` first `SIGABRT` and `frame #5` instead of early-boot
  live printing so cached `/private/var/` / `/var/` `ENOENT` paths never scroll off-screen.

## M3-r16 bring-up (2026-12-01 15:28): x19 container_query_t last_error readout & __mac_syscall ENOTSUP ring
Device r15 (811a98f) captured repeating `wuji: cms-syscalls: #170:34 #381:45` (`csops_audittoken` ->
`__mac_syscall -> ENOTSUP`) in `containermanagerd_system(84)` and showed `x20` was zeroed by `free(x20)`
while `x19` (`0x10170a060`) remained intact. Offline disassembly verified `container_query_get_last_error`
(`0x1cebd1ee8: ldr x0, [x0]; ret`, so `OFF_LAST_ERR = 0x0`) and `container_error_t` (`+0x00 type`,
`+0x08 category`, `+0x10 path`, `+0x18 posix_errno`). r16 adds two zero-spam probes:
- `scripts/wuji_var.c` (`patches/xnu/0002-wuji-ufs-driver.patch`): upgrade `wuji: lsd-mcm-err:` to read
  `x19` at `OFF_LAST_ERR = 0x0` -> `container_error_t` (`type`, `cat`, `errno`, `path`) with fallback
  raw `x19[0..7]` plus `_pthread_kill`-saved `x21`/`x22` (`[fp0 - 32]`).
- `security/mac_base.c` & `scripts/wuji_var.c` (`patches/xnu/0002-wuji-ufs-driver.patch`): record up to
  8 deduplicated failing `__mac_syscall` entries `(tag, policy, call, err)` for `cm`/`cms`/`lsd` silently
  and print one `wuji: mac-sys:` line on `lsd` first `SIGABRT` and `frame #5`.

## M3-r17 bring-up (2026-12-01 15:45): tmpfs 3-step VFS_RENAME_SWAP emulation + host unit test
Device r16 (e18ab6a) exposed the exact ENOTSUP(45) blocker preventing `UMD_INIT` from saving the
persona manifest (`/private/var/keybags/persona.kb`) and `dirs_cleaner` from swapping `/private/var/tmp`,
`/private/var/run`, and `/private/var/mobile/tmp`: stock `tmpfs.kext` does not implement `VNOP_RENAMEX`,
so `VFS_RENAME_SWAP` still returned `ENOTSUP (45)` (while `cms:Sandbox#4=45` was verified against
`libsystem_sandbox` / `Sandbox.kext` `mpo_policy_syscall` to be `_sandbox_container_path_for_audit_token`,
which normally returns `ENOTSUP` for unsandboxed system daemons). r17 fixes `VFS_RENAME_SWAP`:
- `bsd/vfs/kpi_vfs.c` (`patches/xnu/0002-wuji-ufs-driver.patch`): implement `wuji_vn_rename_swap_emul()`
  in `vn_rename()` when `VNOP_RENAMEX` returns `ENOTSUP` with `VFS_RENAME_SWAP` on a writable mount,
  performing a deadlock-free 3-step `VNOP_RENAME` swap via a unique `.wuji_swap_<seq>` entry in `fdvp`
  with full Step-2 and Step-3 rollback, `VROOT`/`EXDEV`/`ENOENT`/`fvp==tvp` guards, and
  `cache_purge` + `vnode_update_identity` for both files (`persona.kb`) and cross-directory swaps
  (`dirs_cleaner`).
- `tests/test_wuji_rename_swap.c`: add 10-case ASan+UBSan host unit test covering same-dir file swap,
  cross-dir dir swap, Step-2/Step-3 rollback, and all error guards.

### r18: 2 GiB `/private/var` tmpfs + post-early-boot `any-exit` + 8-tick `wuji: hb` heartbeat
- Real-hardware `r17` (`6d18fa3`) verified `UMD_INIT` (`persona.kb`) and `dirs_cleaner` `ENOTSUP(45)` eliminated, `lsd` (PID 90) stable with zero `SIGABRT`, and `installd` (PID 189) built `com.apple.LaunchServices-5020-v2.csstore`, then stayed silent at the white Apple logo after frame #5.
- `scripts/wuji_var.c` & `patches/xnu/0002-wuji-ufs-driver.patch`:
  - Expanded `/private/var` `tmpfs` cap to `524288` pages (`2048 MiB` at 4 KiB/page; `131072` nodes) with safe automatic fallback (`262144` -> `131072`) and `/private/tmp` to `65536` pages (`256 MiB`, fallback `16384`), logging exact `bsize/total/free` via `vfs_statfs`.
  - Added post-early-boot global abnormal-exit monitor (`wuji: any-exit pid=%d comm=%s sig=%d code=0x%x desc=%s`), deduplicated by `comm`, max 12 unique process names, zero spam.
  - Added 8-tick `thread_call` heartbeat armed at `frame #5` (`+15/+30/+45/+60/+90/+120/+180/+240s`) printing `wuji: hb` (`frames`, `vsync_arm/vsync_sent`, `/private/var` `var_free`, total procs, and live PIDs for `sb/bb/rb/lsd/inst/icn/act/bud`), plus at `+30s` and `+90s` (if `frames <= 10`) dumping `sb-syscalls` and `bb-syscalls` rings (`enoent` count, CPU ms + delta, thread count).
- `scripts/wuji_legacy_display_probe.cpp`:
  - Exported lock-free `wuji_display_get_stats()` (`__atomic_load_n`) and armed `wuji_hb_arm()` at `frame #5`.
- Gates: `__mod_init_func` total=99 (0 leaks), `_vfstbllist` `apfs@200 < mockfs@296`, stack peaks `wuji_var.o`=416 B (`_wuji_hb_callback`=304 B) & `wuji_legacy_display_probe.o`=304 B, AMFI `0xb40001e0` + `payload.img` readback OK, 6 parallel ASan+UBSan suites PASS (81+ checks).
- `payload.img` SHA-256: `a03c82a14d948c866119e0524da97de862f1086c8b08d58e5d41004b17eb997f`
- `kernel.macho` (AMFI-patched) SHA-256: `c57a06df1220062ddd13f2839783f19a5bbf1c5375aafc87383e05184ca37109`

### r19: Complete iPadOS ADT identity + SpringBoard/backboardd thread backtraces + mobileactivationd crash bt
- Real-hardware `r18` (`c956a60`) heartbeat proved `var_free=1803M`, `lsd=96`/`inst=186`/`icn=189`/`rb=26` stable, while `SpringBoard (sb=27)` slept at `350ms` CPU / `thr=4` (`frames=6`, `vsync=0/0`) and `mobileactivationd` exited via `sig=5 code=0x5`.
- `board.toml`: completed missing/mismatched iPadOS 17.7.11 ADT properties per `docs/guide/mobilegestalt.md` & `docs/guide/skip-setup.md`: added `/chosen/display-scale = 2`, updated `/product/artwork-display-gamut = "P3"`, and added `/product/thin-bezel = 1` (verified all 17 ADT identity/activation/buttons properties in built `kernel.macho.adt`).
- `osfmk/kern/bsd_kern.c` & `scripts/wuji_var.c` (`patches/xnu/0002-wuji-ufs-driver.patch`):
  - Added lock-safe `wuji_snapshot_task_user_regs()` (non-blocking `find_user_regs` snapshot under `task_lock`, immediate `task_unlock`) + `wuji_dump_task_threads_bt()` using `get_task_map_reference()` + `vm_map_read_user()` + `vm_map_deallocate()` to print `sb-th[0..N]` (up to 6 threads) and `bb-th[0]` once at `hb t=30s` when `frames <= 10`.
  - Added one-shot `wuji: act-bt:` user backtrace on first `mobileactivationd` signal exit inside `wuji_record_any_exit()`.
- Gates: `__mod_init_func` total=99 (0 leaks), `_vfstbllist` `apfs@200 < mockfs@296`, stack peaks `wuji_var.o`=416 B & `_wuji_snapshot_task_user_regs` < 1 KiB, AMFI `0xb40001e0` + `payload.img` readback + all 17 ADT checks PASS, 6 parallel ASan+UBSan suites PASS (81+ checks).
- `payload.img` SHA-256: `4dc3ec2bf658f541f0c7461e5a7ba4995c250c645aeea6fd44ba6d9ac3a57d37`
- `kernel.macho` (AMFI-patched) SHA-256: `ca17fc1cd8bf218931b9dd44eb3757e3b8e6baaabe8af7aa6aaaa27afc7aef8d`
- `kernel.macho.adt` SHA-256: `cdcb10749f853ad317c2c5a54f11b5af95b778615beba3bdeae1129b927df325`

### r20: Symbolized r19 traces + all-in-one black-box (16-frame sb-th0, sb-wait peer, bb non-RL scan, 8-frame crash-bt)
- Offline symbolization of `r19` (`02b299b`) traces via `tmp/dsc`:
  - `SpringBoard` `sb-th[0]` blocked inside `libsystem_kernel.dylib` `_mach_msg2_trap -> _mach_msg` <- `libdispatch.dylib +0x35538/+0x358d4` (synchronous XPC/Mach send-and-wait-for-reply).
  - `backboardd` `bb-th[0]` idle in `CoreFoundation` `CFRunLoop` (`+0x50a6c / +0x500dc`).
  - `mobileactivationd` `SIGTRAP` at `_main.cold.5` (`0x1001eeac0`: `brk #0x1`, `"Migration failed."`) called from `_main` (`0x100056148`: `_performMigration`).
- `osfmk/kern/bsd_kern.c` & `scripts/wuji_var.c` (`patches/xnu/0002-wuji-ufs-driver.patch`):
  - Extended lock-safe `wuji_snapshot_task_user_regs()` to capture `x0..x4` under `task_lock` (immediate unlock) and added `wuji_lookup_port_peer_pid()` via `ipc_object_translate` + `ipc_port_get_receiver_task_locked`.
  - One-shot `hb t=30s` (`frames <= 10`) black-box: 16-frame `sb-th[0]` (`f0..f15` in 3 lines), `wuji: sb-wait:` decoding `mach_msg_header_t` (`bits/sz/rem/loc/id`) + receiver daemon `peer=<comm>(<pid>)`, and 16-thread `backboardd` scan printing up to 2 non-RunLoop/non-workq 12-frame stacks (or `bb-th[0]` idle summary).
  - Generalized `crash-bt` in `wuji_record_any_exit()` to print an 8-frame user backtrace (`f0..f7`) for the first 4 distinct processes exiting with `sig != 0 && sig != 9`.
- Gates: `__mod_init_func` total=99 (0 leaks), `_vfstbllist` `apfs@200 < mockfs@296`, stack peaks `wuji_var.o`=416 B / `bsd_kern.o` wuji helpers < 1 KiB, AMFI `0xb40001e0` + `payload.img` readback + ADT checks PASS, 6 parallel ASan+UBSan suites PASS (81+ checks).
- `payload.img` SHA-256: `e88f5c4d7181131df8ed1949bb5cd130bf45a1e0f0b808cd1ceca93d09b52c4e`
- `kernel.macho` (AMFI-patched) SHA-256: `f344aec044f156d38c0eae4eef02e17afe1bbb58ad5d4b1d5e6eddae164c6175`
- `kernel.macho.adt` SHA-256: `9d4d859963054bba81d251e3d9c6e8f9c1b22bf98960a43c8774252d6376a96c`

### r21: Seed mobileactivationd systemgroup/hardware/mad directory skeleton to unblock SpringBoard
- Symbolized `r20` (`6dccfae`) `SpringBoard` 16-frame main-thread stack (`f0..f15`):
  - `SpringBoard` (`+0x1308a8 -> +0x1e0a5c -> +0x1e0a8c -> +0x1e0928`) -> `MobileActivation.framework` `_MAEGetActivationStateWithError` (`f11..f9`) -> `Foundation` `NSXPCConnection` (`f8..f5`) -> `libxpc` `_xpc_connection_send_message_with_reply_sync` (`f4`) -> `libdispatch` -> `_mach_msg2_trap`.
  - `SpringBoard` was waiting indefinitely for `mobileactivationd`, which trapped in `_main.cold.5` (`"Migration failed."`) during `_performMigration` because `wuji_var.c` did not seed the `mobileactivationd` system group container or `/private/var/hardware` / `/private/var/mobile/Library/mad` directories (matching upstream `opi5plus` device-verified 21H461 fix).
- `scripts/wuji_var.c` & `patches/xnu/0002-wuji-ufs-driver.patch`:
  - Added ordered 0755 root-owned directories: `containers/Shared/SystemGroup/systemgroup.com.apple.mobileactivationd/Library/{ucrt,dcrt,internal}`, `hardware/{MobileActivation,dcrt,sdcrt,factory/mfi}`, `mobile/Library/mad{/activation_records}`, `mobile/Library/Logs/mobileactivationd`, `logs/mobileactivationd_restore/{logs,splunk}`, and `root/Library/Lockdown`.
  - Added zero-spam `act-syscalls` ring (printed only if `mobileactivationd` ever still crashes).
- Gates: `__mod_init_func` total=99 (0 leaks), `_vfstbllist` `apfs@200 < mockfs@296`, stack peaks `wuji_var.o`=416 B / `bsd_kern.o`=64 B / `kpi_vfs.o`=448 B, AMFI `0xb40001e0` + `payload.img` readback + ADT checks PASS, 6 parallel ASan+UBSan suites PASS (81+ checks).
- `payload.img` SHA-256: `d1afa65952ad3e2eeb2b6c2e1b80bfcfa0bc98cf78ff3e7c9378fb1e75e9df3a`
- `kernel.macho` (AMFI-patched) SHA-256: `a3f870558584c08b521a323718b0fac5c88ad6361d88804c7ab46d93991213ef`
- `kernel.macho.adt` SHA-256: `ad2eed32303522262aa0a41404de43bd19f879b2c48bdba18de06f27e3b333b6`

### r22: Complete ADT identity/security props (8 new) + SpringBoard no-auto-dim + clean container dirs & act-enoent
- Disassembled `mobileactivationd` `_performMigration` / `_perform_sydro_data_migration_tasks` / `_dealwith_activation` / `_use_hactivation` (`-[DeviceType should_hactivate]`): confirmed zero filesystem errors in `r21` `act-syscalls`, while `/chosen` lacked `board-id`, `security-domain`, and `effective-security-mode-ap`, and root `/` lacked `serial-number` / `mlb-serial-number` / `model-number` / `region-info` / `regulatory-model-number`.
- `board.toml`: added 5 root strings (`serial-number`, `mlb-serial-number`, `model-number`, `region-info`, `regulatory-model-number`) and 3 `/chosen` u32s (`board-id = 0xC`, `security-domain = 1`, `effective-security-mode-ap = 1`), preserving `chip-id = 0x207`.
- `scripts/wuji_var_seed_plists.h`: added `SBDisableAutoDim`, `SBDontDimOrLockOnAC`, `SBDisableIdleSleep` (`true`) to `com.apple.springboard.plist`.
- `scripts/wuji_var.c` & `patches/xnu/0002-wuji-ufs-driver.patch`: removed pre-created `containers/Shared/SystemGroup/systemgroup.com.apple.mobileactivationd*` dirs (which `containermanagerd` moved to `System/Dead/`), kept `hardware/\*`, `mobile/Library/mad`, `root/Library/Lockdown`, and added zero-spam `wuji: act-enoent[0..7]` fallback printed only if `mobileactivationd` crashes.
- Gates: `__mod_init_func` total=99 (0 leaks), `_vfstbllist` `apfs@200 < mockfs@296`, stack peaks `wuji_var.o`=416 B / `bsd_kern.o`=64 B / `kpi_vfs.o`=448 B, AMFI `0xb40001e0` + `payload.img` readback + all 8 new ADT props & `chip-id=0x207` PASS, 6 parallel ASan+UBSan suites PASS (81+ checks).
- `payload.img` SHA-256: `75dd9315eacaf629974b2d57d83049d169ed5dace3b1ea322384f2abf44a7120`
- `kernel.macho` (AMFI-patched) SHA-256: `490745882e005081465417267378b183af72416ece712a3d7272a70283cbdcc1`
- `kernel.macho.adt` SHA-256: `a20a4153b4133bf810b188b70d2d1e812639e9a249d755b6c0b4d0fb5fdbac92`

### r23: Fix /private/var/Keychains (_securityd) & system daemon directory ownership to unblock Keychain / mobileactivationd
- Real-hardware `r22` (`df76dd8`) photo proved `mobileactivationd` passed `-[DeviceType init]` (`act-enoent[7]: /AppleInternal/Lockdown/.hactivateoff`) and `Library/ucrt` `mkdirat (#475:17 EEXIST)`, then failed inside `_perform_sydro_data_migration_tasks` at `_load_certificate -> SecItemCopyMatching()` because `/private/var/Keychains` was root-owned (`0:0 0755`) while `securityd` runs as `_securityd (64:64)` / `mobile (501)` (matching upstream `fajita.md` Keychains owner fix).
- `scripts/wuji_var.c` & `patches/xnu/0002-wuji-ufs-driver.patch`:
  - Changed `Keychains` and `Keychains/Analytics` to `64:299 0775` (`_securityd:systemusers`, writable by both `_securityd` and `mobile`), `protected/trustd` to `282:282 0755` (`_trustd`), `db/timed` to `266:266 0750` (`_timed`), `db/eligibilityd` & `db/os_eligibility` to `297:297 0755` (`_eligibilityd`), `db/lockdown` to `213:213 0755` (`_usbmuxd`), `db/analyticsd` to `263:263 0755`, `networkd` to `24:24 0755`.
  - Added `sec=%d` (`securityd` PID) to `wuji: hb` and zero-spam `sec-syscalls` fallback dumped only if `mobileactivationd` crashes.
- Gates: `__mod_init_func` total=99 (0 leaks), `_vfstbllist` `apfs@200 < mockfs@296`, stack peaks `wuji_var.o`=416 B / `bsd_kern.o`=64 B / `kpi_vfs.o`=448 B, AMFI `0xb40001e0` + `payload.img` readback OK, 6 parallel ASan+UBSan suites PASS (81+ checks).
- `payload.img` SHA-256: `675fb72b641978d9e9aa3b033be47f25ec178893fdac078760d3a95c705bf111`
- `kernel.macho` (AMFI-patched) SHA-256: `3140c5c9d01bf8a4e546e5197401d26c7f7e76d3fde3393d029fae7c286ddf9d`
- `kernel.macho.adt` SHA-256: `5824e6c3282e2e5a5237c50f88322999fa5e921495e9a350adcdc2dca6c3f086`

### r24: Enable 8-core Oryon Gen 3 SMP (6E+2P) + heartbeat `cpus=%u` + dual payloads (`payload.img` & `payload-clean.img`)
- Milestone: `r23` (`e254cc3`) reached the native 1600x2560 iPadOS 17.7.11 graphical lock screen on real Lenovo Legion Y700 Wuji hardware (`procs=203`, `act=129`, `sec=106`, 0 crashes, 0 panics).
- `soc/sm8850/dts/sm8850.dtsi`: tagged `cpu0..cpu5` with `unixnu,cluster-type = "E"` and `cpu6..cpu7` with `unixnu,cluster-type = "P"` (verified 8 cores MPIDR `0x0..0x500, 0x10000..0x10100`, PSCI `method = "smc"`, GICv3 redistributor `0x200000` / stride `0x40000`).
- `board.toml`: enabled 8-core SMP boot args (`smp=1 armcpu-spi-ipi=1 armcpu-self-ipi=1 cpus=8 sched_preemption_disable_debug_mode=0 interrupt-masked-debug-mode=0`, 516 bytes < 1000 B limit).
- `scripts/wuji_var.c` & `patches/xnu/0002-wuji-ufs-driver.patch`: added `cpus=%u` (`processor_avail_count`) to `wuji: hb` and silenced retired `cm-unlink` spam.
- Gates: `__mod_init_func` total=99 (0 leaks), `_vfstbllist` `apfs@200 < mockfs@296`, stack peaks `wuji_var.o`=416 B / `bsd_kern.o`=64 B / `kpi_vfs.o`=448 B, AMFI `0xb40001e0` + dual payload readback + 8-core 6E+2P ADT PASS, 6 parallel ASan+UBSan suites PASS (81+ checks).
- `payload.img` (8-core SMP + `-v vc-text=1`) SHA-256: `ec06e5f89ea1fd9cb3d32a3ce6a1d4eb4dadbedb8d901e001f9aee36c3f5ec1b`
- `payload-clean.img` (8-core SMP, clean screen without `-v vc-text=1`) SHA-256: `d086bf68f56482d8f89f385d59172a6d35e084e2fae9d029b4878ce4d176541d`
- `kernel.macho` (AMFI-patched) SHA-256: `8d7ea1ca7b408856bf8f0c36caf87e332006d5e55ed2baffb076b75a1c98db34`
- `kernel.macho.adt` SHA-256: `d5f2c9d234fdcab94ba25de856181567787317735a5160ef08688267f6108f64`

### r25: Fix SMP early panic (remove `cluster-type` for `MAX_CPU_CLUSTERS=1`) & preserve AFF2 (`#0xFFFFFF`) in `start.s`
- Real-hardware `r24` (`4e6208a`) hung at the DarwinBoot green square before console init due to two root causes:
  1. `unixnu,cluster-type = "E"/"P"` produced 2 clusters while `board_config.h` defines `MAX_CPU_CLUSTERS = 1`, causing an early assertion in `ml_parse_cpu_topology()`.
  2. `osfmk/arm64/start.s:149` masked `MPIDR_EL1` with `#0xFFFF`, truncating AFF2 bit 16 on SM8850 `cpu6 (0x10000)` and `cpu7 (0x10100)`.
- Audited `drivers/ArmCpu/ArmCpu.cpp`: confirmed `wakeRedistributor`, `spiIpiConfigure`, and `signalCPU` already preserve full 24/32-bit affinity, and `armcpu-self-ipi=1` is required alongside `armcpu-spi-ipi=1` to clear `SIGPdisabled`.
- Fixes:
  - `soc/sm8850/dts/sm8850.dtsi`: removed `unixnu,cluster-type` so all 8 cores register cleanly in 1 SMP cluster.
  - `patches/xnu/0002-wuji-ufs-driver.patch` (`osfmk/arm64/start.s`): changed `and x0, x15, #0xFFFF` to `and x0, x15, #0xFFFFFF` (verified binary opcodes `0xd53800af, 0x92405de0` in `kernel.macho`).
  - `board.toml` & `scripts/wuji_var.c`: added `armcpu-diagnostics=1` (537 B cmdline) and one-shot `wuji: smp-diag:` at `t=15s` only if `cpus < 8`.
- Gates: `__mod_init_func` total=99 (0 leaks), `_vfstbllist` `apfs@200 < mockfs@296`, stack peaks `wuji_var.o`=416 B / `bsd_kern.o`=64 B / `kpi_vfs.o`=448 B, AMFI `0xb40001e0` + binary `#0xffffff` + 8-CPU single-cluster ADT + dual payloads PASS, 6 parallel ASan+UBSan suites PASS (81+ checks).
- `payload.img` (8-core SMP + `-v vc-text=1`) SHA-256: `a5e65c879455f9bf8f69519cd1dde4bf94c707a9d1bcfc3945dde12db90fcaa9`
- `payload-clean.img` (8-core SMP, clean screen) SHA-256: `4c30f7e9c1e90757ad91f04a338a083658c066a4bae819dafe5d7c9f3ded58e2`
- `kernel.macho` (AMFI-patched) SHA-256: `97420ee59bb7a3ccbaeb25d036274ca1984013ce2c2948f5e312678e6ae2497f`
- `kernel.macho.adt` SHA-256: `08cb64574c199ff2a5d21e07daaa54b6b2104f0a8f0b3e918d890a8e880bae34`

### r26 (SMP native GICv3 SGI + smp-gic=1, fix Mutex interlock timeout on CPU 1)
- Root cause of r25 CPU 1 `panic(cpu 1 caller 0xfffffff007a1fcb8): Mutex interlock timeout ... @lock_mtx.c:327`:
  - `0xfffffff007a1fcb8` = `lck_mtx_ilk_timeout_panic` (`osfmk/kern/lock_mtx.c:327`, `lock_panic_timeout = 0xc00000` = `12582912` ticks @ 19.2 MHz in `osfmk/arm/locks_arm.c:106`).
  - `r25` passed `armcpu-spi-ipi=1` (software-pended GICD SPI `1008..1015`), which are unroutable on SM8850 Oryon 6+2, dropping cross-CPU IPIs and stalling mutex interlock owners.
  - Audited `drivers/ArmCpu/ArmCpu.cpp` and upstream SM8750 Oryon 6+2 reference (`docs/devices/oneplus13t.md`): `ArmCpu::signalCPU` already encodes full 32-bit `ICC_SGI1R_EL1` affinity including `Aff2` (`[39:32]`), and `wakeRedistributor` matches full `GICR_TYPER` affinity.
- Fixes:
  - `board.toml`: replaced `armcpu-spi-ipi=1` with `smp-gic=1` (`smp=1 smp-gic=1 armcpu-self-ipi=1 cpus=8 armcpu-diagnostics=1`), matching `oneplus13t` native GICv3 SGI + CPU 0 pre-PSCI remote GICR setup (`IGROUPR0`, `ISENABLER0` for SGI 0 + Timer PPI 27).
  - `scripts/wuji_var.c` (synced to `0002-wuji-ufs-driver.patch`): added 1-line SMP status `wuji: smp: online=%u ipi=%llu/%llu` (`processor_avail_count`, `armcpu_ipi_sent`, `armcpu_ipi_interrupts`) in `wuji_print_proc_snapshot()`.
- Artifacts:
  - `kernel.macho` (raw): `1cde2219adc729a3f535c38bdb73be66cb14ff308f22fa62bd54b7db20b40420`
  - `kernel.macho` (AMFI no-PMGR): `e8866069ff250b57a864865d6c75c65908c5f792449c0c5255df033bec024aef`
  - `kernel.macho.adt`: `49c3dddb1763e36dc387e7b4f59e52124501bd642db1096bddefde5a3dea5835`
  - `payload.img` (verbose `-v vc-text=1`): `6e7f7a0b1e7abf5e9221f1cd2906771943544d45bbeac6861fcd857ab912472a`
  - `payload-clean.img` (clean, no `-v vc-text=1`): `732d1fc922fced90b1943be66abad6b74c4574c01e235f367f4b4a33c780259b`

### r27 (Full 6-part SM8850 8-core SMP audit: fix ml_get_cpu_number AFF2 collision + SMP hygiene + per-CPU T/I telemetry)
- Root cause of r26 CPU 0 Data Abort (`pc=0xfffffff007424550`, `lr=0xfffffff0074244e4`, `x20=0xfffffff007ad70c0` = `&CpuDataEntries[1]`):
  - `0xfffffff007424550` = `_cpu_start + 0xd4` (`stp x9, x19, [x8, #0x1c8]` with `first_thread` in `x8 == NULL`).
  - `osfmk/arm64/machine_routines.c:1254` (`ml_get_cpu_number`) masked `phys_id &= MPIDR_AFF1_MASK | MPIDR_AFF0_MASK` (`0xFFFF`), stripping `AFF2` (`0x10000`) on SM8850 `cpu6 (0x10000)` and `cpu7 (0x10100)`.
  - Consequently `cpu6` collided with `cpu0` (re-running boot-CPU `IOCPUInterruptController` registration) and `cpu7` collided with `cpu1`, re-calling `ml_processor_register(log_id=1)` and overwriting `CpuDataEntries[1]` with a fresh zeroed `cpu_data_t` while `cpu1`'s `startThread` was entering `_cpu_start(1)`.
- Full 6-part offline audit verified:
  1. Stock TB324ZC `vendor_boot_a.img` DTB (`Canoe v2 SoC`) matches `sm8850.dtsi` 100%: `GICD 0x17000000/0x10000`, `GICR 0x17080000/0x200000`, `redistributor-stride=0x40000`, 8 CPUs `0x0..0x500, 0x10000, 0x10100`, `arm,armv8-timer` 19.2 MHz PPI 27, PSCI `smc`.
  2. `drivers/ArmCpu/ArmCpu.cpp` full path: `wakeRedistributor`, `enableGic` (`smp-gic=1`), `startCPU` (`PSCI CPU_ON`), and `signalCPU` (`ICC_SGI1R_EL1` with `Aff2` `[39:32]`) all support 8-core `Aff2` cleanly.
  3. Secondary CPU `start.s` (`#0xFFFFFF`, `VBAR_EL1 = ExceptionVectorsBase`, `TTBR1_EL1 = cpu_ttep`, `SCTLR_EL1_DEFAULT`) + `arm_init_cpu` (`PAN`, `cpu_timebase_init`, `_enable_virtual_timer` with zero remaining `CNTP_*` writes under Gunyah) verified clean.
  4. Single-cluster `MAX_CPU_CLUSTERS=1` (`pset0`) + `wuji_ufs` mutexes verified; replaced shared static path buffers in `wuji_var.c` with local stack buffers + atomic trylock.
- Fixes:
  - `soc/sm8850/patches/xnu/0004-sm8850-mpidr-aff2-cpu-number.patch` (added to `soc/sm8850/patches/xnu/series`): change `ml_get_cpu_number` mask to `MPIDR_AFF2_MASK | MPIDR_AFF1_MASK | MPIDR_AFF0_MASK` (`#0xffffff`, verified in binary at `_ml_get_cpu_number`).
  - `scripts/wuji_var.c` (synced to `0002-wuji-ufs-driver.patch`): SMP-safe local buffers + atomic trylock, plus 1-line all-core health telemetry (`wuji: smp: reg=%u online=%u T=0x%02x I=0x%02x ipi=%llu/%llu` and `cpus=%u/%u T=%02x I=%02x` in `wuji: hb`).
  - `tests/test_wuji_smp_mpidr.c`: new ASan+UBSan host unit test (15/15 PASS) reproducing old `0xFFFF` collision and verifying `0xFFFFFF`, `GICR_TYPER`, `0x40000` stride, `ICC_SGI1R_EL1`, and `T`/`I` masks.
- Artifacts:
  - `kernel.macho` (raw): `0b326cd753000ee425d5144be59661df2d74652c2c0550004795c57e0aa72fa5`
  - `kernel.macho` (AMFI no-PMGR): `f7b498c7c133a898c826e12894978aa940288e8f85ef3e1b9f6b514fd3b536da`
  - `kernel.macho.adt`: `715be3ecc4e9d514fe2d1ac168cd1f59a5eb25c3da69b2b3daad1310a93d5a8a`
  - `payload.img` (verbose `-v vc-text=1`): `133ec5ae24c9ba0abfb38b6fb70733b3ebda987117ff43351e39a46eeed656ea`
  - `payload-clean.img` (clean, no `-v vc-text=1`): `7509b83bd560af4b58535cf782692903b8acd718a84e343b5d1c04856b6cddff`

### r28 (Phase 2: Goodix GT9976N SPI Touch + Physical Buttons + Native 21H461 IOHIDFamily/IOHIDEventDriver)
- Hardware & ABI truth audited directly from stock TB324ZC `vendor_boot_a.img` (`Canoe v2 SoC` DTB + `gt9976n_thp_core.ko`), `dtbo_a.img[35]`, and 21H461 prelinked `kernel.macho`:
  1. **Goodix GT9976N Touch (`gt9976n_thp`, `chip-type=3`)**: QUPv3 SE19 (`0x01A80000`, Mode 0, 8 bpw), SPI19 TLMM GPIOs `48=MISO / 49=MOSI / 50=CLK / 51=CS`, Reset `GPIO 7`, IRQ `GPIO 158` (falling-edge), TLMM base `0x0F100000` (size `0x102000`, stride `0x1000`), panel coordinates `16000 x 25600` (exact 10:1 of `1600 x 2560`).
  2. **Touch Power Rails**: `iovdd` = RPMh VRM `L4B_E0` (`pmh0101_l4`, 1.8V NPM mode 3, `cmd-db @ 0x81C60000`, `apps_rsc drv@2 @ 0x18920000` TCS `0xD00`); `avdd` = SPMI0 `pmh0110@8` `pinctrl@8800` `gpio8` (`PID 0x8F`, output-high).
  3. **Physical Buttons**: `Vol+` = TLMM `GPIO 101` (active-low); `Power` (`KPDPWR_N` bit 7) & `Vol-` (`RESIN_N` bit 6) = SPMI0 `pmk8850@0` `pon_hlos@1300` (`PID 0x13`, `INT_RT_STS +0x10`); `Vol+ & Vol-` chord mapped to `AC Home` (`0x0C/0x0223`) as fallback lock-screen unlock / home trigger.
  4. **GT9976N SPI Protocol (from `gt9976n_thp_core.ko`)**: 8-byte read prefix `[0xF1, addr3..0, 0xFF, 0xFF, 0xFF]`, 5-byte write prefix `[0xF0, addr3..0]`, link test 5x`0xAA` @ `0x10000`, `version @ 0x10014` (28B `sum16`), `ic_info @ 0x10070` (TLV + Berlin-D fields), supporting both Berlin-D coordinate mode and THP 2D mutual-cap adaptive-baseline 3x3 centroid tracker.
  5. **21H461 Native Apple HID Matching**: Prelinked `com.apple.iokit.IOHIDEventDriver`'s sole non-deferred personality is `Peppy Touch Display` (`IOProviderClass=IOHIDInterface`, `Transport="FIFO"`, `DeviceUsagePairs=[{0x0C, 0x01}]`). `WujiHidInput : public IOHIDDevice` (207-slot vtable audited, 10 owned overrides, late-inited with 0 `__mod_init_func` leaks) publishes `Transport="FIFO"`, `Built-In=true`, `DisplayIntegrated=true`, and dual collections (Report 1: `0x0D/0x04` 10-finger TouchScreen with `Untouch 0x34` + `TransducerIndex 0x38`; Report 2: `0x0C/0x01` Consumer Control).
- Implementation:
  - `board.toml`: added `QcomGeniSpi` to `[components] include` (all r27 8-core SMP args & patches preserved untouched).
  - `scripts/wuji_goodix_proto.{h,c}`: freestanding GT9976N SPI framing, `version`/`ic_info` parsers, Berlin-D + THP dual-mode touch parser, button debouncer + `Vol+&Vol- -> AC Home` chord, and Apple 21H461 HID descriptor + report encoders.
  - `scripts/wuji_hid_input.cpp`: 21H461-qualified `WujiHidInput` (`IOHIDDevice` -> `IOHIDEventDriver`), built & vtable-audited via `scripts/build-gop-legacy-display.py`.
  - `scripts/wuji_input_hw.cpp`: TLMM (`0x0F100000`), RPMh `L4B_E0`, SPMI0 `pmh0110@8 GPIO8` + `pmk8850@0 pon_hlos`, `GPIO 7` reset, dual-insurance `QcomGeniSpi` FIFO + automatic TLMM 4-wire GPIO-SPI (`GPIO 48..51`) fallback, GT9976N handshake, deferred `thread_call` poll, and `wuji_input_get_stats()`.
  - `scripts/wuji_legacy_display_probe.cpp`, `scripts/wuji_display_stubs.c`, `scripts/wuji_var.c` (synced to `0002-wuji-ufs-driver.patch`): invoke `wuji_input_schedule_probe()` and append `tch=%u/%u btn=%u` to `wuji: hb`.
  - `tests/test_wuji_goodix_hid.c`: 24/24 PASS under clang ASan+UBSan (`-Wall -Wextra -Werror`); all 8 host suites PASS in parallel.
- Gate verification:
  - Gate 1: `__mod_init_func` total=99, 0 late-init leaks (`WujiHidInput` cleanly deferred).
  - Gate 2: `_vfstbllist` `apfs@200 < mockfs@296`, `_apfs_mountroot`, AMFI `0xb40001e0`, `start.o` & `_ml_get_cpu_number` `#0xffffff`, all input/HID symbols & strings present.
  - Gate 3: all stack frames `< 1024 B` (`wuji_var.o` 416 B, `bsd_kern.o` 64 B, `kpi_vfs.o` 448 B, `wuji_input_hw.o` 448 B, `wuji_hid_input.late.o` 48 B, `wuji_goodix_proto.o` 192 B, `GeniSpi.o` 160 B).
  - Gate 4: `mcopy` readback verified on both `payload.img` (`-v vc-text=1`) and `payload-clean.img` (no `-v vc-text=1`), 8-CPU ADT + trustcache exact match.
  - Gate 5: 8/8 parallel ASan+UBSan host suites PASS.
- Artifacts:
  - `kernel.macho` (raw): `f4638f2868d017be3fcffdf865142ecb3c3c859037526f0e7a0889c52eb50c89`
  - `kernel.macho` (AMFI no-PMGR): `2ae857f29cbdcdc6c08b9bc07d69075bff86f229c0d7be48e8ce85e3f5f594b5`
  - `kernel.macho.adt`: `4090ad7928d8bb62dd67d65d0d50b9b6c8155ae9b8f69fa5a4c3aeba8d5e66de`
  - `payload.img` (verbose `-v vc-text=1`): `ae5bbafd676ffa7bb7ebb4216f03cbee82e1f19fcb96419209c4562774f05245`
  - `payload-clean.img` (clean, no `-v vc-text=1`): `430b199871db9d4b3db12dd925ac09d7dd73f289bb135d663a1930396fee13e5`

### r29 (Zero-lockup staged S1-S6 input probe: pure TLMM GPIO-SPI default, 15s post-UFS delay, fixed RPMh RSC v3 status & cmd-db mapping)
- Root cause of r28 silent bus hang right after `wuji: NativeLegacyDisplay published` (UFS at `rsr readback=0x1`, before `wuji: touch:` printed):
  1. **Unclocked QUPv3 SE19 (`0x01A80000`) access**: `canoe_v2.dts` `spi@1a80000` requires `clocks = <0x49 0x80>` (GCC QUP4 SE0) + 3 NoC interconnects; reading `GENI_FW_REVISION_RO` without GCC clock enable hangs SM8850 AXI/NoC immediately.
  2. **Early UFS bus contention**: `r28` scheduled `wuji_input_probe` at 400 ms, colliding with `wuji: ufs: probe`.
  3. **RPMh RSC v3 & cmd-db audit fixes** (verified against stock TB324ZC `Canoe v2` DTB #8 + DTBO #35):
     - `aop_cmd_db_region@81c60000` (size `0x20000`, `no-map` DRAM): switched to `kIOMapWriteCombineCache` + aligned 32-bit reads only; query `"L4B_E0"` first (matching `qcom,resource-name = "L4B_E0"`), fallback `"ldob4"`.
     - `apps_rsc@18900000` `drv-2 @ 0x18920000` (`qcom,tcs-offset = 0xd00`, `qcom,tcs-distance = 0x2a0`): fixed `RSC_DRV_STATUS` offset from `+0x0C` to `+0x18`.
     - `arbiter@c400000` (`qcom,ee=0`, `chnl_map 0x0C403000/0x8000`, `obsrvr 0x0C4C0000/0x400000`, `chnls 0x0C900000/0x400000`, `spmi0 chnl_owner 0x0C42A000/0x8000`): confirmed exact addresses, `pmh0110@8` `pinctrl@8800` `gpio8` (`PID 0x8F`) and `pmk8850@0` `pon_hlos@1300` (`PID 0x13`), bounded channel index `< 1024`.
- Implementation (`scripts/wuji_input_hw.cpp`):
  - Delay `wuji_input_schedule_probe()` to **15000 ms** (`wuji-input-delay=` override; `wuji-input=0` kill-switch) so UFS, APFS root, `launchd`, and native iPadOS lock screen boot cleanly first.
  - Default strictly to pure **TLMM 4-wire GPIO-SPI (`GPIO 48..51` @ `0x0F100000`)**; never map or touch `0x01A80000` unless `wuji-touch-geni=1` is explicitly passed.
  - Staged probe with pre-MMIO visible breadcrumbs (`S1..S6`) and atomic acquire/release handoff to the poll callback:
    - `S1 tlmm+hid`: map TLMM, configure `Vol+ (GPIO 101)` + `IRQ (GPIO 158)`, start `WujiHidInput` (`Transport="FIFO"`) and arm poll immediately.
    - `S2 gpio-spi-probe`: reset `GPIO 7` + pure GPIO-SPI link test (`5x 0xAA @ 0x10000`); if link passes on bootloader-preserved rails, skip `S3`/`S4`/`S5` completely.
    - `S3 cmddb+rsc` -> `S4 spmi-avdd` (`100 ms` power-on delay per DTBO #35) -> `S5 gpio-spi-retry` (only if `S2` failed).
    - `S6 spmi-pon`: single test-read of `pmk8850 pon_hlos` (`INT_RT_STS +0x10`); only arm `ponObs` for polling if the test read succeeds cleanly.
- Gate verification:
  - Gate 1: `__mod_init_func` total=99, 0 late-init leaks.
  - Gate 2: all `S1..S6` breadcrumbs, `_vfstbllist` `apfs@200 < mockfs@296`, `_apfs_mountroot`, AMFI `0xb40001e0`, `start.o` & `_ml_get_cpu_number` `#0xffffff`.
  - Gate 3: all stack frames `< 1024 B` (`wuji_input_hw.o` max 496 B, `wuji_hid_input.late.o` 48 B, `wuji_goodix_proto.o` 192 B, `GeniSpi.o` 160 B).
  - Gate 4: `mcopy` readback verified on both `payload.img` (`-v vc-text=1`) and `payload-clean.img` (no `-v vc-text=1`), 8-CPU ADT + trustcache exact match.
  - Gate 5: 8/8 parallel ASan+UBSan host suites PASS.
- Artifacts:
  - `kernel.macho` (raw): `e1c8be868f6fb16a811fe6fe598de5d058951abe8952293a6a584256b0b5b879`
  - `kernel.macho` (AMFI no-PMGR): `a31d6cfc3738fce58b37e0ce52d2d36fbd3fab3835b9961afccf9e27eba26495`
  - `kernel.macho.adt`: `662505a8bf96db423bd0588a1651373c6fc076e3f7162c5bcdd812d6b1505da6`
  - `payload.img` (verbose `-v vc-text=1`): `c7432150a0f77c355731c7b708f15204a9671a1bdece516b368eb02cab5b026e`
  - `payload-clean.img` (clean, no `-v vc-text=1`): `2f448bca24de0ce8544f7e4473a829d0ab0a004804cbf5a066b6bb5ddb32f72c`

### r30 (Stock-module-verified SM8850 cmd-db.ko + qcom_rpmh.ko RSC v3 + spmi-pmic-arb.ko v8 + pinctrl-spmi-gpio.ko LV/MV)
- Root causes of r29 `S3 l4b=0x0` and `S4` Read SEA (`pc=0xfffffff007a1772c`, `str w8, [x0, #0x10]` @ `0x0C900000 + apid*0x1000`), verified directly by disassembling stock TB324ZC `vendor_boot_a.img` `.ko` modules:
  1. **`cmd-db.ko` (`0x81C60000`)**: `rsc_hdr[8]` starts at `+0x08` (stride `0x10`, not `+0x10`/stride 24), data table starts at `+0x90` (not `+0xD0`), VRM `slv_id == 4` (not `3`), and `entry.addr` is at `+0x10` (not `+0x0C`).
  2. **`qcom_rpmh.ko` (`apps_rsc drv-2 @ 0x18920000`)**: SM8850 RSC v3 (`ver_major >= 3` at `drv+0x04`) uses `CMD_STRIDE=0x18`, `CONTROL=+0x24`, `STATUS=+0x28`, `CMD_ENABLE=+0x2C`, `CMD_MSGID=+0x34`, `CMD_ADDR=+0x38`, `CMD_DATA=+0x3C`, `MSGID=0x00010108` (`write|resp_req|len=8`), and `__tcs_set_trigger` 4-step write sequence.
  3. **`spmi-pmic-arb.ko` (`arbiter@c400000`, `spmi@c426000`) — SM8850 IS PMIC ARBITER v8 (`ver >= 0x80000000`)**:
     - `max_apid_bus0 = core[+0x04] & 0x1FFF`;
     - `chnl_map @ 0x0C403000` stores `ppid = val & 0x1FFF` in bits `[12:0]` (not `[19:8]`);
     - `obsrvr @ 0x0C4C0000` slot offset is **`(apid << 5) + (ee << 18)` (`apid * 0x20`)**;
     - `chnls @ 0x0C900000` slot offset is **`apid << 9` (`apid * 0x200`)**, NOT `apid * 0x1000`! Multiplying by `0x1000` jumped 8x past the APPS-owned channel into another EE's XPU-protected slot, causing the exact `0x96000010` SEA at `pc=0xfffffff007a1772c`.
     - Added full-table scan preferring `owner == 0 (APPS EE)` when multiple APIDs map to the same `ppid`, hard `owner == 0` guard before touching `chnls`, and 4 KiB page-aligned slot mapping (`map_phys_slot_nc`).
  4. **`pinctrl-spmi-gpio.ko` (PMH0110 LV/MV GPIO8)**: `MODE_CTL (+0x40)` digital output is **`0x01`** (not legacy `0x10`), with `DIG_VIN_CTL(+0x41)=0x01`, `DIG_PULL_CTL(+0x42)=0x05`, `DIG_OUT_SRC_CTL(+0x44)=0x80`, `EN_CTL(+0x46)=0x80`.
- Implementation & tests:
  - `scripts/wuji_goodix_proto.{h,c}`: added freestanding `wuji_cmd_db_parse()`, `wuji_spmi_arb_extract_ppid()`, `wuji_spmi_arb_select_apid()`, `wuji_spmi_arb_slot_offset()`.
  - `scripts/wuji_input_hw.cpp`: wired all 4 verified fixes, added `S3 hdr=... ver=... vrm=...` (plus L-prefix VRM sample fallback), `S4 ver=... apid=... owner=... ok=...`, `S5` reset (`10ms` low -> `100ms` high), and `S6 apid=... rt=... ok=...` via read-only `obsrvr`.
  - `tests/test_wuji_goodix_hid.c`: expanded to 25/25 PASS (ASan+UBSan) covering `cmd-db` layout + PMIC Arbiter v8/v7 APID selection, owner guard, and `0x20`/`0x200`/`0x1000` slot math.
- Gate verification:
  - Gate 1: `__mod_init_func` total=99, 0 late-init leaks.
  - Gate 2: all `S1..S6` diagnostics, `_vfstbllist` `apfs@200 < mockfs@296`, `_apfs_mountroot`, AMFI `0xb40001e0`, `start.o` & `_ml_get_cpu_number` `#0xffffff`.
  - Gate 3: all stack frames `< 1024 B` (`wuji_input_hw.o` 496 B, `wuji_hid_input.late.o` 48 B, `wuji_goodix_proto.o` 192 B, `GeniSpi.o` 160 B).
  - Gate 4: `mcopy` readback verified on both `payload.img` (`-v vc-text=1`) and `payload-clean.img` (no `-v vc-text=1`), 8-CPU ADT + trustcache exact match.
  - Gate 5: 8/8 parallel ASan+UBSan host suites PASS (`test_wuji_goodix_hid` 25/25).
- Artifacts:
  - `kernel.macho` (raw): `851a8299fed549c9dfdb4c0ba7cffece14bd1d1d01961e718f7778d35338f94d`
  - `kernel.macho` (AMFI no-PMGR): `8bee2393efd6e9172e3eea8080e5949a03ece18a9418f9881ad33674852a3b7a`
  - `kernel.macho.adt`: `1c182b2342b145c4ada8316d783f8f7dcfac4d6e6c154477c4819c6877e51134`
  - `payload.img` (verbose `-v vc-text=1`): `7380d2e817509c523716e70991d1be988303958e2fa00fc9edee971e9742b198`
  - `payload-clean.img` (clean, no `-v vc-text=1`): `944d9e12026b395f0d60c69e2f1de6c4497ca0543ec5a6820102b61e3a7c404c`

### r31 (Disable DriverKit hijack via dk=0 for in-kernel IOHIDEventDriver + persistent hb t=15s S2-S6 summary + RSC_DRV_ID +0x00 + relaxed touch IRQ poll)
- Root cause of r30 `DK: AppleUserHIDEventDriver-0x1000001ae waiting for server` (which hijacked `WujiHidInput` and stalled live physical button events `btn=2 -> btn=14`):
  - XNU `iokit/Kernel/IOUserServer.cpp:88` defaults `TUNABLE(SInt64, gIODKDebug, "dk", kIODKEnable)` so `AppleUserHIDDrivers.dext` outscored prelinked in-kernel `com.apple.iokit.IOHIDEventDriver` (`Peppy Touch Display`, `Transport="FIFO"`, `DeviceUsagePairs=[{12,1}]`), then hung waiting for `driverkitd` (jetsam-killed).
  - XNU `iokit/Kernel/IOService.cpp:3909-3912` cleanly skips all `isDext` personalities when `!(kIODKEnable & gIODKDebug)` — i.e., boot-arg **`dk=0`**!
- Fixes:
  1. **`board.toml`**: added `"dk=0"` to `kernel_args` (present in both `payload.img` and `payload-clean.img`), ensuring `WujiHidInput -> IOHIDInterface` binds directly to prelinked in-kernel `IOHIDEventDriver` (`Peppy Touch Display`) with zero DriverKit server wait.
  2. **`scripts/wuji_hid_input.cpp`**: added `DigitizerCollectionDispatch=true` (`IOHIDEventDriver.cpp:1123`) and `HIDDefaultBehavior=""` on `WujiHidInput`.
  3. **`scripts/wuji_input_hw.cpp`**:
     - Fixed `RSC_DRV_ID` read offset from `+0x04` to **`+0x00`** (defaulting `is_v3 = true` for SM8850 when `ver_major == 0 || ver_major >= 3`).
     - Relaxed `wuji_input_poll_cb` IRQ gate: poll whenever `irq_low || hadTouch || ((pollTicks & 1) == 0)` (every 32 ms even if `GPIO 158` is a short edge pulse or inverted polarity), counting `tchPolls`.
     - Cached full `S2..S6` results and exposed `wuji_input_dump_summary()` (`wuji: in-summary: ...` + optional `wuji: in-summary-vrm:` up to 6 L-prefix VRM names if `L4B_E0` misses), called at `hb t=15s` so it never scrolls off before lock screen.
  4. **`scripts/wuji_var.c` + `patches/xnu/0002-wuji-ufs-driver.patch` + `scripts/wuji_display_stubs.c`**: invoke `wuji_input_dump_summary()` at `hb t=15s` and lower heavy `sb-th`/`bb-th` dump threshold from `frames <= 10` to **`frames <= 5`**.
- Gate verification:
  - Gate 1: `__mod_init_func` total=99, 0 late-init leaks.
  - Gate 2: `wuji: in-summary:`, `DigitizerCollectionDispatch`, `_wuji_input_dump_summary`, `_vfstbllist` `apfs@200 < mockfs@296`, `_apfs_mountroot`, AMFI `0xb40001e0`, `start.o` & `_ml_get_cpu_number` `#0xffffff`.
  - Gate 3: all stack frames `< 1024 B` (`wuji_input_hw.o` 496 B, `wuji_var.o` 416 B, `kpi_vfs.o` 448 B, `wuji_hid_input.late.o` 48 B, `wuji_goodix_proto.o` 192 B, `GeniSpi.o` 160 B).
  - Gate 4: `mcopy` readback verified `dk=0` + 8-core SMP + 8-CPU ADT + trustcache on both `payload.img` (`-v vc-text=1`) and `payload-clean.img` (no `-v vc-text=1`).
  - Gate 5: 8/8 parallel ASan+UBSan host suites PASS (`test_wuji_goodix_hid` 25/25).
- Artifacts:
  - `kernel.macho` (raw): `23465654e7169a18fcc2521b2131e659a199b8646c833dc79ed8ef09d8cd01d9`
  - `kernel.macho` (AMFI no-PMGR): `ee264eddcebd001f309b43112092b3201f091d4063dba9ecbb5c4ca67c3cc0ed`
  - `kernel.macho.adt`: `1306613d1972ff817292c036efb4a1bc397f496765b64fafe66b503ef04ff9ec`
  - `payload.img` (verbose `-v vc-text=1`): `1f71c367ea8faf788ab94298deb5638d2def36ef4c2c1394aa440be8887e6718`
  - `payload-clean.img` (clean, no `-v vc-text=1`): `d1291ef85680f3d57eadc41a272319fe8ee3f2b4611f21f053c7c08a220416cb`

### r32 (Line A + Line B root fixes & full X-ray readback: PMIC7 LDO HPM mode=7, reset-low power-on, Consumer Menu 0x40 Home, WujiHidInput slot 91 handleOpen + IORegistry/HW readback)
- Offline audit against stock TB324ZC `rpmh-regulator.ko`, `gt9976n_thp_core.ko`, `canoe_v2.dts`, and 21H461 `IOHIDFamily`:
  1. **Line B (`S3` `L4B_E0` VRM mode bug — root cause of `S5(0, 0x00)`)**: Stock `rpmh-regulator.ko` `rpmh_regulator_mode_map_pmic7_ldo` proves `pmic_mode=3` is **`REGULATOR_MODE_STANDBY (0x8)`** (retention/sleep), while **`pmic_mode=7`** is **`REGULATOR_MODE_FAST (0x1)` = full active HPM 1.8V**.
  2. **Line B (Power-on sequencing & drive strength)**: Stock `gt9976n_thp_core.ko` (`goodix_thp_power_on`) holds `GPIO 7` (Reset) LOW before enabling `iovdd` (`L4B_E0` 1.8V HPM `mode=7`) -> `1 ms` -> `avdd` (`pmh0110@8 GPIO8`) -> `20 ms` -> release `GPIO 7` HIGH -> `100 ms` (`goodix,power-on-delay-us = 100000`). Confirmed GT9976N boots from internal flash (`<CustomInfoInFlash>`), SPI read/write prefix matches stock `goodix_thp_spi_read/write` byte-for-byte, and `qupv3_se19_spi_pins` (`GPIO 48..51`) uses 12 mA drive strength (`drv_str = 5`).
  3. **Line A (`WujiHidInput` -> `IOHIDInterface` -> `IOHIDEventDriver` -> `backboardd`)**:
     - Changed Consumer Control bit 3 (`Vol+ & Vol-` chord) from browser `AC Home (0x223)` to native iOS/iPadOS Hardware Home Button **`kHIDUsage_Csmr_Menu (0x40)`**.
     - Overrode `slot 91` (`WujiHidInput::handleOpen`, qualified 11-slot vtable `[0,1,7,14,21,86,87,91,171,173,180]`) to print `wuji: hid: opened by %s`, track `descCount`, `openCount`, `repOk`, `repErr`, and inspect the live IORegistry subtree (`WujiHidInput -> child -> grandchild`).
- Hardware readback diagnostics (printed at `hb t=15s`, zero scroll-off):
  - Appended `hid(desc=%u,open=%u,rep=%u/0x%x,drv=%s)` to `wuji: in-summary:`.
  - Added 1 compact line `wuji: in-hw: avdd(st=%02x 40=...) cfg(7=... 48=... 49=... 50=... 51=... miso=...) r14=...` reading back `pmh0110@8 GPIO8` `+0x05/+0x40..+0x46` via read-only `obsrvr`, TLMM `CFG` of `GPIO 7/48..51`, `MISO` level, and raw 4B @ `0x10014`.
- Gate verification:
  - Gate 1: `__mod_init_func` total=99, 0 late-init leaks.
  - Gate 2: `wuji: hid: opened by `, `wuji: in-hw: avdd(`, `hid(desc=...)`, `__ZN12WujiHidInput10handleOpenEP9IOServicejPv`, `_vfstbllist` `apfs@200 < mockfs@296`, `_apfs_mountroot`, AMFI `0xb40001e0`, `start.o` & `_ml_get_cpu_number` `#0xffffff`.
  - Gate 3: all stack frames `< 1024 B` (`wuji_input_hw.o` 496 B, `wuji_hid_input.late.o` 112 B, `wuji_var.o` 416 B, `kpi_vfs.o` 448 B, `wuji_goodix_proto.o` 192 B, `GeniSpi.o` 160 B).
  - Gate 4: `mcopy` readback verified `dk=0` + 8-core SMP + 8-CPU ADT + trustcache on both `payload.img` (`-v vc-text=1`) and `payload-clean.img` (no `-v vc-text=1`).
  - Gate 5: 8/8 parallel ASan+UBSan host suites PASS (`test_wuji_goodix_hid` 25/25).
- Artifacts:
  - `kernel.macho` (raw): `7b1a7553934ed436ce86bc66c8398dec112c79ccc20a0136d5c2cc1d3c9497db`
  - `kernel.macho` (AMFI no-PMGR): `131385e8724ae2bbf342673c3341c4f2fccbbc13185f404ce5bdf18eff724be4`
  - `kernel.macho.adt`: `9cfb0f84c23a4c9b010ccfee7f37a4e3f3c8634fd8c6d0ccedb79c9e5cd6642a`
  - `payload.img` (verbose `-v vc-text=1`): `6500455adfa0aec91d595ac0b30d04cb012e1340c5523d983d43fd52500915ed`
  - `payload-clean.img` (clean, no `-v vc-text=1`): `63e92591f6cb2a772eed733b151b93297ef9f93c7e0ac81a33093b9476083ccd`

### r33 (Goodix GT9976N SM8850 TLMM eGPIO ownership fix + PMH0110 push-pull drive + L4B_E0/AVDD read-only SPMI electrical readback)
- Real-hardware `r32` milestone: unlocked native 8-core iPadOS 17.7.11 Home Screen via `Vol+ & Vol-` (`Consumer Menu 0x40`), confirming all physical buttons (`Power`/`Vol+`/`Vol-`/Home chord) and `WujiHidInput -> IOHIDInterface -> IOHIDEventDriver` (`hid(desc=1,open=1,rep=5/0x0)`), leaving only GT9976N SPI returning `r14=00000000` with `cfg(7=b40 48=940 49=b40 50=b40 51=b40 miso=0)`.
- Offline audit against stock TB324ZC `pinctrl-canoe.ko`, `pinctrl-msm.ko`, `pinctrl-spmi-gpio.ko`, `dtbo_a.img[35]`, `canoe_v2.dts`, `qcom_rpmh.ko`, `rpmh-regulator.ko`, and `gt9976n_thp_core.ko`:
  1. **Root Cause (SM8850 TLMM eGPIO ownership bit 11/12)**: `pinctrl-canoe.ko` `egpio_groups` explicitly contains all 5 touch pins (`gpio7` RST, `gpio48` MISO, `gpio49` MOSI, `gpio50` CLK, `gpio51` CS) while excluding `gpio101` (Vol+) and `gpio158` (IRQ). `pinctrl-msm.ko` `msm_pinmux_set_mux()` proves that whenever `TLMM_GPIO_CFG` bit 11 (`0x800` `EGPIO_PRESENT`) is `1`, bit 12 (`0x1000` `EGPIO_ENABLE`) **MUST** be `1` to route the pin to APPS/HLOS TLMM (`0` routes the pin away to remote eGPIO/LPASS). `r32` wrote `0x340`/`0x140` with bit 12 = `0`, disconnecting all 5 touch pins from APPS TLMM. Fixed via freestanding `wuji_tlmm_build_gpio_cfg()` (reads `old_cfg`, sets bit 12 whenever bit 11 is set).
  2. **Electrical Hardening (`avdd`: `pmh0110@8 GPIO8`, `SID=8, PID=0x8F`)**: Verified `pinctrl-spmi-gpio.ko` `pmic_gpio_config_set` writes `DIG_OUT_DRV_CTL (+0x45) = (out_buf_cfg << 4) | out_strength`. Explicitly wrote `+0x45 = 0x01` (CMOS push-pull, HIGH drive) before `EN_CTL (+0x46 = 0x80)`.
  3. **Electrical Readback (`iovdd`: `L4B_E0` = `pmh0101@1 LDO4`, `SID=1, PID=0xC4` per DTBO #35 `periph-1c4-supply` + `avdd` `+0x08`/`+0x45`)**: Added zero-write read-only `obsrvr` snapshot (`snapshot_spmi_rails_obsrvr()`) printed unconditionally in `wuji: in-hw: l4b(ap=.. st=.. en=.. md=.. mv=..) avdd(st=.. rt=.. drv=.. 40=...) cfg(7=.. 48=.. 49=.. 50=.. 51=.. miso=..) r14=...`.
  4. **Bit-Bang SPI Timing**: Hardened `gpio_spi_half_cycle()` (`32` nops) and `IODelay(2)` CS setup/hold; verified `goodix_thp_board_init` boots directly from internal flash (`0x10000` 5B link test -> `100 ms` -> `0x10014` 28B version).
- Gate verification:
  - Gate 1: `__mod_init_func` total=99 (`97 + 1 + 1`), 0 late-init leaks.
  - Gate 2: All `r33/r32` input/HID/TLMM symbols (`_wuji_tlmm_build_gpio_cfg`, `_wuji_input_probe`, `_wuji_hid_input_*`, etc.) present in `kernel.macho.amfi`.
  - Gate 3/4/5/6: Dual `payload.img` (`-v vc-text=1 dk=0` + 8-core SMP) & `payload-clean.img` (no `-v vc-text=1`, keeping `dk=0` + 8-core SMP) verified via `mcopy` (kernel + trustcache + ADT `cpu0..cpu7` + handoff parity).
  - Gate 7 & 8 Host Suites: `porting-record.py check` PASS; 8/8 parallel ASan+UBSan suites PASS (`test_wuji_goodix_hid` 30/30).
- Artifacts:
  - `kernel.macho` (raw): `90144f724d60b98e2c2cc1780236cf95b31878a96dee0d5d43ac7af67adc4221`
  - `kernel.macho` (AMFI no-PMGR): `fb627d302f23fe1cd89451b5c13fb7281a211750db8e20f2a4149a71fe3212f0`
  - `kernel.macho.adt`: `570f852dc52695b51d82786228bf4a3fa649429574db6c9039ddb35963eb5a5f`
  - `payload.img` (verbose `-v vc-text=1`): `429b87d49e48c3cd5b9e391b7a9958e163b50429622fda9465beea777a057ad8`
  - `payload-clean.img` (clean, no `-v vc-text=1`): `32c29774d611873a1a953e3534713a26d54cd24cf3d7492dc2c1c68b96d4ca2a`

### r34 (Goodix GT9976N `ic_info` v2 TLV (`ic=229`) + THP `0x000A` mutual sub-package parser + negative mutual-cap polarity + sync clear)
- Real-hardware `r33` milestone: 100% physical layer bring-up verified on TB324ZC (`L4B_E0 1800mV HPM`, `avdd rt=01 drv=01`, TLMM eGPIO `0x1b40/0x1940`, SPI `S5(1,0xaa)`, `r14=4245524c` `"BERLIN/9976N"`, `ic=229`, `irq=0` data ready), leaving only `ic=229` parsing and THP frame extraction.
- Offline audit against stock TB324ZC `vendor_a/lib64/libgdix_afe.so` (`init_fw_info`, `print_fw_info`, `convert_fw_info`, `vendor_open_project`), `gt9976n_thp_core.ko` (`goodix_thp_get_frame`, `goodix_poll_rawdata`, `goodix_thp_set_reg`), and `vendor_a/firmware/goodix_test_limits.csv`:
  1. **`ic_info` v2 TLV (`buf[3] == 2`, `len=229`)**: `rec_type 0x78 p+0x12` was `fw_buffer_addr` (config buffer), NOT `frame_data_addr`! Exact `libgdix_afe.so` TLV layout:
     - `rec 0x14`: `p[0]=drv_num (28)`, `p[1]=sen_num (44)` (matches `goodix_test_limits.csv` `44 rows x 28 cols`, `72` self channels).
     - `rec 0x78`: `p+0x00=cmd_addr`, `p+0x12=fw_buffer_addr`.
     - `rec 0xA0`: `p+0x00=frame_data_addr`, `p+0x04=frame_len`, `p+0x07=touch_data_addr`, `p+0x0F=max_x`, `p+0x11=max_y`.
     - `rec 0x12C`: `p+0x00=mutual_raw_addr`, `p+0x36=esd_addr`.
  2. **THP sub-package framing (`goodix_poll_rawdata` `0x109ec..0x10ab8`)**: `GT9976N` boots directly into active THP streaming (`vendor_open_project`/`vendor_afe_start` send zero mode-switch commands). Frame header (`16 B`) has `hdr[10] = sub_pkg_cnt`; sub-packages start at offset `16` with `(u16 len, u16 type)`; **`type 0x000A`** holds the `44 x 28` `int16_t` mutual capacitance grid at **`+12`**! Added `wuji_goodix_extract_thp_mutual()`.
  3. **Mutual-cap touch polarity & grid capacity**: Raised tracker capacity to `48 x 48` (no `cols > 32` clamp) and switched `wuji_thp_tracker_process()` to `abs(grid - baseline)` (threshold `160` > `100` noise floor) so negative mutual-cap finger drops trigger cleanly; write `0x00` to `frame_addr` after each frame read to clear sync & release `irq=0`.
  4. **Diagnostics & SPI speed**: Bumped `thpBuf` to `8192 B`, tuned bit-bang SPI half-cycle (`12` nops, `1 us` CS), appended `ic(tx=.. rx=.. cmd=0x.. f=0x.. c=0x..) pkt=<8B hex>` to single-line `wuji: in-hw:`.
- Gate verification:
  - Gate 1: `__mod_init_func` total=99 (`97 + 1 + 1`), 0 late-init leaks.
  - Gate 2: All 12 `r34/r33/r32` symbols verified in `kernel.macho.amfi`.
  - Gate 3/4/5/6: Single verbose `payload.img` (`-v vc-text=1 dk=0` + 8-core SMP) verified via `mcopy` (kernel + trustcache + ADT `cpu0..cpu7` + handoff parity).
  - Gate 7 & 8 Host Suites: `porting-record.py check` PASS; 8/8 parallel ASan+UBSan suites PASS (`test_wuji_goodix_hid` **36/36**).
- Artifacts:
  - `kernel.macho` (raw): `b216eb2aa76f930f0a312255272e5f3cc52622dbbbb325c01c3a2e0997bbd2e5`
  - `kernel.macho` (AMFI no-PMGR): `0ae30756cf7addcacd6f8e1455d8271816c1771fc0de0198a22696e50f7acca3`
  - `kernel.macho.adt`: `fa5212112272288275e0a411e4c57e62be8ed454fad319e8d4748b70467fe7f4`
  - `payload.img` (verbose `-v vc-text=1`): `a2b2fdd11a48349890621d77877e86e10564afc2f56c7acfbd24eb631419f25a`

### r35 (Goodix GT9976N THP4 torn-frame guard, 16+16 warmup baseline, unidirectional polarity, anti-ghost filter & single-burst SPI)
- Real-hardware `r34` milestone: `WujiHidInput -> IOHIDInterface -> IOHIDEventDriver` touch delivery chain 100% live-verified (even unlocked lock screen & launched Safari!), leaving only THP4 ghost touches (`1534` triggers in `1718` polls over 15s) and coordinate jitter/inaccuracy.
- Offline binary audit against stock TB324ZC `vendor_a/lib64/libgdix_tsa.so` (`ParseFramedataThp4`, `ParseFramedata+0x304`, `RefUpdate`, `GetDiff`, `CoordTransform`, `MutualDataReadyProc`), `goodix_config.cfgb`, and `goodix_test_limits.csv`:
  1. **THP4 torn-frame guard (`ParseFramedataThp4` `0x17c8f8..0x17c904`)**: `head_seq = le16(buf+1)` MUST equal `tail_seq = le16(buf+flen-6)`. Reading ~2.7 KB in 10 separate 256 B bit-bang chunks exceeded GT9976N's 8.3 ms (120 Hz) scan period, causing mid-read SRAM overwrites. Fixed by enlarging static BSS `spiTx/spiRx[8208]`, accelerating `gpio_spi_xfer` (cached register pointers, 4-nop half-cycle), reading the entire frame in **one atomic SPI burst** when `irq_low`, and rejecting any frame with `head_seq != tail_seq` via `wuji_goodix_validate_thp_frame()`. Also accepts both `0x000A` and `0x000B` mutual sub-packages (`ParseFramedata+0x304` `0x17bb2c..0x17bb64`).
  2. **Verified mutual-cap polarity (`RefUpdate` `0x1516e0` + `GetDiff` `0x16d868`)**: `+0x8b` is `ref` (baseline), `+0x93/+0xbb` is `raw`, and `diff = ref - raw`. Touch strictly reduces mutual capacitance; switched `wuji_thp_tracker_process()` to unidirectional `diff = baseline - grid > 0` (rejecting opposite-polarity spikes) plus a whole-frame glitch guard (`>30%` cells jumping `>2000`).
  3. **Verified `44 x 28` orientation (`goodix_test_limits.csv` + `goodix_config.cfgb` `id=0x2e` `gstCoordTranCfg[0]=0x01`)**: SRAM mutual buffer is row-major `44 rows (sen_num, Y 2560 px) x 28 cols (drv_num, X 1600 px)` with rounded-corner cells at `(0,0)/(0,27)/(43,0)/(43,27)`; `id=0x2e` swaps TSA's internal `(r,c)` -> `(X=col, Y=row)` with `inv_x=0, inv_y=0`.
  4. **Anti-ghost filtering & calibration (`wuji_goodix_proto.c`)**: 16-frame startup warmup discard + 16-frame integer average baseline; quiet-only slow idle baseline drift (`max_abs_diff < 120` & 0 active/pending contacts, frozen during touch); dual-threshold hysteresis (`press_peak=320`, `press_sum3x3=640`, `release_peak=160`, `release_sum3x3=240`); 2-frame confirmation debounce (0% single-frame ghost touches); 3x3 weighted centroid + edge extrapolation + 70/30 low-pass smoothing; compact 1-line `wuji: tch-cal:` telemetry printed once at `hb t=15s`. `WujiHidInput` HID descriptor left 100% untouched.
- Gate verification:
  - Gate 1/2: `__mod_init_func` unchanged (0 late-init leaks); `wuji_goodix_validate_thp_frame`, `wuji_goodix_extract_thp_mutual_ex`, `wuji_thp_tracker_process`, `wuji: tch-cal:` verified in `kernel.macho.amfi`; ADT `cpu0..cpu7` verified.
  - Gate 3/4/5/6: Single verbose `payload.img` (`-v vc-text=1 dk=0` + 8-core SMP, no `payload-clean.img`) verified via `mcopy` (kernel + trustcache + ADT + handoff parity).
  - Gate 7 & 8 Host Suites: `porting-record.py check` PASS; 8/8 parallel ASan+UBSan suites PASS (`test_wuji_goodix_hid` **46/46**).
- Artifacts:
  - `kernel.macho` (raw): `10f5a7ab759e031a2163725fc819cf1b292f578b8043107e57ba6db2f1a8e607`
  - `kernel.macho` (AMFI no-PMGR): `a533a483b8a344e5be888d4a327fe1df67e3aa3049760791a706fe09324b2851`
  - `kernel.macho.adt`: `fc3a30abbcfb7af821cda6005c0ce1a680970576d566e1f43465f993632ed850`
  - `payload.img` (verbose `-v vc-text=1`): `2b002bc9463fb1075505d696a98a892c8eebbf1bfd7bde5f2704781490cf2e57`

### r36 (SM8850 GCC QUP4 clocks + QUP4 SE19 hardware SPI 9.6 MHz to eliminate THP4 read tearing + fail/seq/us diagnostics)
- Real-hardware `r35` confirmed 0 ghost touches (`tch=0/0`), while `wuji: tch-cal: ok=0 torn=2160` pinpointed why no frames passed: bit-bang GPIO-SPI over Device-nGnRnE TLMM MMIO took ~20 ms per ~2.7 KB THP4 frame (>8.33 ms 120 Hz scan period), causing 100% mid-read SRAM overwrites (`head_seq != tail_seq`).
- Offline verification against stock TB324ZC `gt9976n_thp_core.ko` (`goodix_thp_get_frame`, `goodix_poll_rawdata`), `gcc-canoe.ko`, `pinctrl-canoe.ko`, and `canoe_v2.dts`:
  1. **THP4 header & tail-seq confirmed**: `goodix_thp_get_frame` + `goodix_poll_rawdata` + `libgdix_tsa.so` `ParseFramedataThp4` all agree on `sum16(hdr[0..13]) == le16(hdr[14..15])`, byte-length `flen = le16(hdr[3..4])`, and torn-frame guard `head_seq = le16(buf+1) == tail_seq = le16(buf+flen-6)`. GT9976N firmware on TB324ZC is pure THP raw-frame (`f=c=0x10474`).
  2. **SM8850 GCC QUP4 SE19 clocks (`gcc-canoe.ko`, zero GDSC required)**: Program `gcc_qupv3_wrap4_s0_clk_src` RCG2 (`0x001A9014`) to 19.2 MHz `bi_tcxo` (`CFG=0, UPDATE=1`, zero PLL dependency), vote all 5 branches in `GCC_APCS_CLOCK_BRANCH_ENA_VOTE_3` (`0x00152018` bits `[26:22] = 0x07C00000`), and poll `CLK_OFF == 0` on all 5 CBCRs (`0x23548`, `0x2354C`, `0x23550`, `0x23564`, `0xA9004`) BEFORE touching QUP4 MMIO (prevents SM8850 NoC hang).
  3. **QUP4 SE19 hardware SPI (`0x01A80000` + wrapper `0x01AC0000`, `pinctrl-canoe.ko`)**: Mux `GPIO 48..51` to `func = 1` (`qup4_se0_l0..l3`, 6 mA, preserving `EGPIO_ENABLE` bit 12 via `wuji_tlmm_build_func_cfg()`), run `QcomGeniSpi` FIFO PIO at **9.6 MHz** (fallback **4.8 MHz**, ~2.3–4.5 ms per 2.7 KB frame < 8.33 ms scan period) with `gt_link_test` verification and automatic clean fallback to GPIO-SPI (overrideable via `wuji-touch-geni=0`).
  4. **Exact rejection telemetry**: Added `fail_reason` (`1=hdrsum, 2=flen, 3=seq, 4=sub`), `hseq`, `tseq`, `bus`, and single-frame read duration `us` to single-line `wuji: tch-cal:`. `WujiHidInput` HID descriptor left 100% untouched.
- Gate verification:
  - Gate 1/2: `__mod_init_func` unchanged (`99 = 97+1+1`), `_geni_spi_init`, `_geni_spi_transfer`, `_wuji_tlmm_build_func_cfg`, `_wuji_goodix_validate_thp_frame`, `wuji: tch-cal:` verified; ADT `cpu0..cpu7` verified.
  - Gate 3/4/5/6: Single verbose `payload.img` verified via `mcopy` (kernel + trustcache + ADT + handoff parity).
  - Gate 7 & 8 Host Suites: `porting-record.py check` PASS; 8/8 parallel ASan+UBSan suites PASS (`test_wuji_goodix_hid` **54/54**).
- Artifacts:
  - `kernel.macho` (raw): `ff724f5205ba847517c4d5e5367c59cbf0c16f8400dc11cf4e9646bdc516d8f0`
  - `kernel.macho` (AMFI no-PMGR): `7a9465c6255aa2d69b2af48ac75be78e8f47648dfc2bc112ce6646dc915fcbcb`
  - `kernel.macho.adt`: `2d76e2578256ff2572fc0d00f81d651997bfd94b0b4ffa7e5271bbdded82e2a0`
  - `payload.img` (verbose `-v vc-text=1`): `9fcb1854bcf760acc7d3c2e5ca4cb356a64e43547aeeee87e49209ada560a966`

### r37 (Fix QcomGeniSpi CS/FIFO bugs + 60 MHz GPLL0_OUT_EVEN -> 20 MHz QUP4 SE19 hardware SPI + persistent `wuji: in-spi:`)
- Real-hardware `r36` proved zero bus hang (8/8 cores to iPadOS desktop), `gcc_enable_qup4_se19_clocks()` passed, and measured true THP4 frame size `flen=3402 sub=7` (45.055 ms on GPIO-SPI), while `S5b geni fallback->gpio` fired inside `geni_probe`.
- Offline disassembly of stock TB324ZC `spi-msm-geni.ko`, `spi-geni-qcom.ko`, and `gcc-canoe.ko` pinpointed two exact bugs in `r36` + the 60 MHz SE clock path:
  1. **Hardware CS0 never asserted (`spi-geni-qcom.ko` `0x1090..0x10a8` vs `GeniSpi.c` line 107)**: `GeniSpi.c` clears `SE_SPI_TRANS_CFG.CS_TOGGLE = 0` without issuing `SPI_CS_ASSERT (0x40000000)` / `SPI_CS_DEASSERT (0x48000000)`, so muxing `GPIO 51` to `qup4_se0_l3` kept CS0 idle HIGH during `gt_link_test()`. Fixed by muxing only `GPIO 48..50` (MISO/MOSI/CLK) to `func=1` (preserving `EGPIO_ENABLE` bit 12) and driving `GPIO 51` (CS) manually in software around `geni_spi_transfer()` with 1 us setup/hold.
  2. **`GeniSpi.c` TX FIFO overflow & IRQ clear ordering on >64 B transfers (`spi-geni-qcom.ko` `0x13c0..0x1450`)**: `GeniSpi.c` wrote `SE_GENI_M_IRQ_CLEAR` BEFORE `handle_tx()`, causing level-triggered `TX_FIFO_WATERMARK` to re-latch and trigger a double-fill `TX_FIFO_WR_ERR` on multi-FIFO transfers (such as 3,402 B THP4 frames). Fixed in `drivers/QcomGeniSpi/GeniSpi.c` by checking actual `SE_GENI_TX_FIFO_STATUS` free words in `handle_tx()` and clearing `SE_GENI_M_IRQ_CLEAR` AFTER `handle_rx()` + `handle_tx()`. Verified with both `QcomGeniSpi/Test/geni-spi.c` and a strict 16-word-FIFO overflow-enforcing 3,410 B ASan+UBSan loopback test (0 overflows).
  3. **60 MHz `GPLL0_OUT_EVEN` SE clock (`gcc-canoe.ko` `gcc_parent_map_0` + `ftbl_gcc_qupv3_wrap1_s4_clk_src`)**: `CFG_RCGR = 0x609` (`GPLL0_OUT_EVEN 300 MHz / 5 = 60 MHz`, pure integer divider) enables **20 / 15 / 10 / 5 MHz** SPI SCLK (20 MHz reads 3,402 B in **~1.36 ms**; 15 MHz in **~1.81 ms**), with automatic fallback to `19.2 MHz bi_tcxo` (`9.6 / 4.8 MHz`) and then GPIO-SPI. Each candidate speed verifies both `gt_link_test` AND a 256 B multi-FIFO `ic_info` checksum readback.
  4. **Persistent bottom telemetry**: Added single-line `wuji: in-spi: s5b_rc=.. cbcr_fail=.. hw_ver=.. fw_rev=.. proto=.. if_dis=.. dma_en=.. geni_rc=.. rb=.. spi_khz=..` right after `wuji: in-hw:` at `hb t=15s`. `WujiHidInput` HID descriptor left 100% untouched.
- Gate verification:
  - Gate 1/2: `__mod_init_func` unchanged (`99 = 97+1+1`), `_geni_spi_init`, `_geni_spi_transfer`, `wuji: in-spi:`, `wuji: tch-cal:` verified; ADT `cpu0..cpu7` verified.
  - Gate 3/4/5/6: Single verbose `payload.img` verified via `mcopy` (kernel + trustcache + ADT + handoff parity).
  - Gate 7 & 9 Host Suites: `porting-record.py check` PASS; 8/8 parallel ASan+UBSan suites (`test_wuji_goodix_hid` **60/60**) + `QcomGeniSpi/Test/geni-spi.c` + 3,410 B strict FIFO test ALL PASS.
- Artifacts:
  - `kernel.macho` (raw): `7ecedf10b6ae9dfce20c58ce2220f2ec70fe7c5ed52ae0c6bc341efcd7d5bbe0`
  - `kernel.macho` (AMFI no-PMGR): `4da05e118c22373150c730e5a556b32ccd3066b379aa625f6630fef3e4ea3d4e`
  - `kernel.macho.adt`: `259bf5acddbeec7a127a4ba8e005faf1c00390a8cd2e1884f4848719132a6abe`
  - `payload.img` (verbose `-v vc-text=1`): `2450324d5ee4fd4644940ac4e4e5fb3940211ea49cc1461791c2f53e742c7f45`

### r38 (SM8850 `apps-smmu@15000000` QUP4 `SID=0x523` bypass + `QUP4 SE19` `GENI_SE_DMA` 20 MHz hardware SPI)
- Real-hardware `r37` `wuji: in-spi:` proved: all 5 GCC QUP4 clocks + 60 MHz `GPLL0_OUT_EVEN` are live (`cbcr_fail=0x0`), `QUP4 SE19` is live with SPI firmware (`hw_ver=0x40030000`, `fw_rev=0x00000102`, `proto=1`), and **the sole failure cause was `if_dis=0x1` (`FIFO_IF_DISABLE=1`) + `dma_en=0x1`**, so FIFO PIO timed out (`geni_rc=-110`).
- Offline verification against `canoe_v2.dts` (`qcom,qupv3_4_geni_se@1ac0000` `iommus = <0x23 0x523 0x00>`, `dma-coherent`), `wuji_ufs.c.txt` (`apps-smmu@15000000`), and `QcomGeniSpi/GeniSpi.c`:
  1. **Mandatory SM8850 SMMU stream bypass (`apps-smmu@15000000`, `SID=0x523`)**: Reused `wuji_ufs`'s proven SMR+S2CR+CBAR+CBA2R+SCTLR pure-bypass planner to assign `QUP4` (`SID=0x523`) a free top context bank + SMR slot (skipping UFS's slot) with full register readback; refuses DMA if SMMU bypass fails (0% risk of secure-watchdog reset).
  2. **`GENI_SE_DMA` full-duplex SPI**: Allocates two physically contiguous 16 KiB DMA buffers via `IOBufferMemoryDescriptor::inTaskWithPhysicalMask`, wires ARM64 `dc cvac`/`dc civac` + `dsb sy` cache callbacks, clears `SE_GSI_EVENT_EN=0`, enables `GENI_SE_DMA` (`use_dma=1, poll_only=2`), keeps manual software `GPIO 51` CS framing, and waits for `SE_GENI_STATUS & M_ACTIVE` to drain in `GeniSpi.c` before deasserting CS.
  3. **Fallback & diagnostics**: Tightened fallback `gpio_spi_xfer()` inner loop (removed redundant per-bit `dsb sy`, safe under Device-nGnRnE TLMM ordering) and expanded `wuji: in-spi:` with `smmu=slot/bank`, `gsi`, `irq`, `dtx`, `drx`, `tin`, `rin`. `WujiHidInput` HID descriptor left 100% untouched.
- Gate verification:
  - Gate 1/2: `__mod_init_func` unchanged (`99 = 97+1+1`), `_geni_spi_init`, `_geni_spi_transfer`, `wuji: in-spi:`, `S5b smmu sid=` verified; ADT `cpu0..cpu7` verified.
  - Gate 3/4/5/6: Single verbose `payload.img` verified via `mcopy` (kernel + trustcache + ADT + handoff parity).
  - Gate 7 & 10 Host Suites: `porting-record.py check` PASS; 8/8 parallel ASan+UBSan suites (`test_wuji_goodix_hid` **60/60**) + `QcomGeniSpi/Test/geni-spi.c` + 3,410 B 64-bit PA `GENI_SE_DMA` + cache + `M_ACTIVE` test ALL PASS.
- Artifacts:
  - `kernel.macho` (raw): `2628fe28939965c8f7fca6970127a00740f9ea63af282eae957157162991b010`
  - `kernel.macho` (AMFI no-PMGR): `f2f1046844f290ea589c0b87756a58709f1a5cd35a8dad899a46e4fa5a37e511`
  - `kernel.macho.adt`: `fbda30c70fa470f97323e5ba2b9eaf568e63345565f63ca92afdcde98c36fc7b`
  - `payload.img` (verbose `-v vc-text=1`): `55f31c35934f784283db4d24c3b5e5b1e1d1c39d2daf2563430113a483587626`

### r39 (SM8850 QUP4 Hardware DFS 20 MHz SPI DMA + GPIO 158 INT Sync + Tap/Swipe Lift-Up Fix)
- **Root Cause 1 (`4,347 us` = 3.2x slowdown in r38)**: Disassembly of stock `gcc-canoe.ko` (`gcc_dfs_clocks` +0x2c0 -> `gcc_qupv3_wrap4_s0_clk_src` `0xA9014`, stride `0x13C`) proved TZ/devcfg runs `QUP4 SE0` in **Hardware DFS mode** (`SE_CMD_DFSR @ 0xA9028` bit 0 = `1`), where `CFG_RCGR` writes are ignored and `SE_GENI_CLK_SEL` (`0x7C`) selects `SE_PERF_DFSR[0..7]` (`0xA9030 + 4*n`). `r38` wrote `SE_GENI_CLK_SEL = 0` (slot 0 = `19.2 MHz`) with `div = 3` (`6.40 MHz` -> `3410*8/6.4M = 4,262 us`, measured `4,347 us`).
  - **Fix**: Vote `GCC_APCS_GPLL_ENA_VOTE (0x52020) |= 1` (`GPLL0`), read `SE_CMD_DFSR` + `SE_PERF_DFSR/M/N[0..7]`, decode exact DFS rates (`wuji_gcc_rcg2_dfs_calc_hz`), select best `(clk_sel, div)` targeting `20 MHz` (`wuji_gcc_rcg2_build_spi_plan` -> ~1.4 ms per 3,410 B DMA transfer), and always issue ONE single-shot 3,410 B DMA read once `knownThpLen` is learned.
- **Root Cause 2 (57% tearing)**: `4.35 ms` unsynchronized reads inside an `8.33 ms` (120 Hz) window.
  - **Fix**: Synchronize DMA reads to `GPIO 158` (Touch INT, verified non-eGPIO in `pinctrl-canoe.ko`) active-low transitions (2 ms active / 3 ms idle cadence, counting edges in `edge=%u`), with 24 ms failsafe kick and torn-frame contact preservation (never emits bogus lift-up).
- **Root Cause 3 (Long-press worked, light tap & swipe failed)**:
  1. `wuji_hid_encode_touch_report()` zeroed `(X, Y) = (0, 0)` on Lift-Up, causing Apple `UIKit` to see `UITouchPhaseEnded` at `(0, 0)` (`touchUpOutside`, cancelling taps & corrupting swipe release velocity);
  2. Thresholds (`press_peak=320, press_sum=640`) + 2-frame confirm were too high for live `r38` signal (`base=9970, min=9751, idle_maxd=109`);
  3. Active-slot match radius (`2.2 cells`) dropped `ContactID` during fast swipes, and `ScanTime` used fake `+80` instead of real `100 us` clock.
  - **Fix**: `wuji_hid_encode_touch_report_ex()` maps fixed per-ID HID slots and preserves `(prev.x, prev.y)` on Lift-Up; calibrated thresholds `press_peak=175, release_peak=95, press_sum=280, release_sum=140` with 1-frame immediate confirm for multi-cell fingertip blobs (`pos_cells >= 2`, rejecting single-cell spikes); 5.0-cell active match radius + responsive 80/20 smoothing (fast-move bypass >120 px); real monotonic `100 us` `ScanTime` from `mach_absolute_time()`. Telemetry appends `pkd=%d ent=%d/%d edge=%u` and `dfs=%u/%u div=%u`.
- **Verification**: 10/10 host ASan+UBSan suites PASS (`test_wuji_goodix_hid` 72/72, `geni_se_dma` 3,410 B single-shot + DFS `clk_sel=3` PASS, all UFS/SMP/crypto/root/rename suites PASS).
- **Artifacts**: `kernel.macho` `975429baac6cbeb71d0db9d526f046a2007cf80c874d7d6eeaa590b13f8a9916`, `payload.img` `f08f12e966d8865b9f0db8c3d347bb5ab2b29fda91f847aa158baf39845c4b1f`.

### r40-usb (Phase 3 Step 1: SM8850 DWC3 High-Speed USB CDC-ACM Kernel Serial Console + Touch Flood Stopgap)
- **Offline Hardware Verification (`gcc-canoe.ko` + `dwc3-msm.ko` + `canoe_v2.dts`)**:
  - `gcc_usb30_prim_gdsc` (`0x00139004` bit 31 `PWR_ON`) + `tcsr_usb2_clkref_en` (`0x01FD505C` bit 0) + 5 core CBCRs (`0x39018, 0x39090, 0x39094, 0x3902C, 0x39028`, all direct `enable_reg == cbcr_reg` bit 0) + HS-only PIPE pseudo-clock `gcc_usb30_prim_phy_pipe_clk_src` (`0x39074 = 2` -> `bi_tcxo`, verified `gcc_parent_map_12 = [(12,0),(0,2)]`).
  - `QSCRATCH` (`0x0A6F8800`): `GENERAL_CFG (0xF8808)` utmi-as-pipe sequence (`|= 0x100`, 100us, `|= 0x9 & ~0x2`, 100us, `&= ~0x100`, verified `dwc3-msm.ko` `0x8a00..0x8a60`), `HS_PHY_CTRL (0xF8810)` VBUS override (`|= (1<<20)|(1<<23)`, verified `0xa538..0xa56c`), `SS_PHY_CTRL (0xF8830)` clear `LANE0_PWR_PRESENT` (`&= ~(1<<24)`).
  - `apps-smmu@15000000` independent bypass slot for `SID = 0x40` (non-overlapping with UFS and QUP4 `SID=0x523`, full readback verification, zero `FSR` writes).
- **Implementation (`wuji_usb_cdc_proto.h/.c`, `wuji_usb_cdc.cpp`)**:
  - Safe staged probe (`U1 gdsc/clk -> U2 smmu(0x40) -> U3 gsnpsid -> U4 dwc3_init -> U5 run_stop`, toggleable via `wuji-usb-cdc=1|0`, scheduled at 12s via `wuji-usb-delay`), Warm Attach preserving UEFI M31 eUSB2 PHY & PTN3222 on C1 (`DCTL.CSFTRST` only), Windows 10/11 zero-driver `usbser.sys` CDC-ACM (`Class=0x02`, `VID=0x1D6B / PID=0x0104`, EP0 + EP `0x81` Int IN + EP `0x82` Bulk IN + EP `0x02` Bulk OUT).
  - Lock-free 64 KiB `wuji_log_ring` continuously mirroring XNU `msgbufp` (all kernel `printf` since boot) + Bulk OUT interactive console (`h`=heartbeat, `t`=touch/SPI dump, `r`=USB regs, `?`=help) + persistent `wuji: usb-cdc:` summary at `t=15s`.
- **Minimal Touch Flood Stopgap (`wuji_input_hw.cpp` only, zero SPI/DMA changes)**:
  - Tracks & skips duplicate `head_seq` (`dup=%u`), enforces 100% idle silence after lift-up, and caps sustained Move HID reports to `<= 120 Hz` (`>= 8 ms`, keeping instant Down/Up transitions) so `backboardd` never floods.
- **Verification**: 10/10 host ASan+UBSan suites PASS (`test_wuji_usb_cdc` descriptors/EP0/CDC/64K ring/SMMU `SID=0x40`/TRB PASS, `test_wuji_goodix_hid` 72/72 PASS, all UFS/SMP/crypto/root/rename/GeniSpi PASS).
- **Artifacts**: `kernel.macho` `1f91245e68695c3f091a64c48c7ca18298decf18c49c9a4d84af1061e0c2e115`, `payload.img` `906214d398df3069fbae5ffaa670527ec6381c23ab5a1f1f7bef11caa6ead8d0`.

### r41 (Phase 2 Touch Finish: CMR + Anti-Stuck Recal + 2-Tier Confirm + COM4 Live Tuning & BOOTFB!)
- **P0 Touch Ghost Elimination (`wuji_goodix_proto.h/.c`, zero SPI/DMA changes)**:
  - Per-frame Common-Mode Rejection (`cm_offset`: trimmed background mean for `|diff| <= 120`, exact even-n median fallback; peak detection on `net[i] = diff[i] - cm_offset`).
  - Extended warmup (`64+32` frames = ~0.85s, 0 HID reports during warmup), Q5 fixed-point `1/32` IIR idle baseline tracking (zero truncation drift), connected-component palm filter (`>36` cells -> `palm++`), stuck-slot auto-lift (`>10s` stationary `<15px`), and 3 anti-stuck recalibration safety valves (`>25%` jump `>120`, `|cm_offset| > 150` x15, `>=5` fingers x15 -> `rebal++`).
  - Two-tier confirmation (`press_peak=175, release_peak=96`): clear fingertip (`>=260 & >=3 cells`) confirms on frame 1; light touch (`175..259 & >=2 cells`) requires 2 consecutive frames (~16ms, blocking 1-frame EMI spikes).
- **P1 COM4 Enhancements (`wuji_usb_cdc.cpp`, `wuji_usb_cdc_proto.h/.c`, `wuji_input_hw.cpp`)**:
  - Bulk OUT `XFERCOMPLETE` copies received bytes and re-arms Bulk OUT TRB immediately BEFORE executing commands/flushing TX (eliminates `Write()` timeouts).
  - Live commands: `m` (`wuji: tch-cal:` with `cm/rebal/palm` + Top-5 `(tx,rx,raw,ref,net)` + active coords), `e <press> <rel>` (live thresholds), `a <swap> <invx> <invy>` (live axis remap), `c` (manual recal).
  - Forced `wuji_var.o` rebuild so `hb t=15s` prints `wuji: usb-cdc:`.
- **P1 `BOOTFB!` Safe Fastboot Reboot (offline-verified from `dtbo_a_03..07` & `qcom-reboot-reason.ko`)**:
  - Exact SM8850 `PMK8850@0` (`SID=0`), `sdam@7100` (`PID=0x71`), `restart@48` (`REG=0x48`, `bits=<1,7>`): `"bootloader" = 0x02` shifted to `bits[7:1]` -> `0x04` (RMW preserving bit 0 -> `0x04/0x05`).
  - Strict 7-byte `"BOOTFB!"` + CR/LF match; mandatory SPMI obsrvr readback verify (`rb == want && ((rb>>1)&0x7f) == 0x02`) — refuses reboot on any mismatch; flushes USB 50ms then executes `PSCI_SYSTEM_RESET (0x84000009)` via `smc #0`.
- **Verification**: 10/10 host ASan+UBSan suites PASS (`test_wuji_goodix_hid` 90/90 PASS, `test_wuji_usb_cdc` commands + `BOOTFB!` + readback reject PASS).
- **Artifacts**: `kernel.macho` `ff68f43207f04f11e5608f9cc60245874ca9f107dab1fd4efb6070230c56b9c1`, `payload.img` `8d976b711fcaae332dcfd438668d6e3c04ad1ad3254d722d65c1f3441f226c99`.

### r42 (Touch Accuracy & Sensitivity Root Fix: GT9976N TX-Major 28x44 Transpose + Per-TX-Column OLED CMR)
- **Live COM4 Root-Cause Evidence**: Single-finger top-left hold on `r41` lit linear indices `44, 88, 89, 132, 133`, proving GT9976N THP4 mutual matrix memory is **TX-major** (`raw[tx * 44 + rx]`, 28 TX rows x 44 RX cols, `stride=44`), NOT `44x28` (`stride=28`). Slicing with `stride=28` shattered 1 finger into 4 phantom contacts across the screen and split `3x3` blobs.
- **Implementation (`wuji_goodix_proto.h/.c`, `wuji_input_hw.cpp`, zero SPI/DMA/USB changes)**:
  - Added `wuji_goodix_transpose_thp_tx_major()` converting `raw[tx*44 + rx]` into display-aligned `grid[rx*28 + tx]` (`tx=0..27 -> X=0..1600`, `rx=0..43 -> Y=0..2560`, portrait top-left `(0,0)`).
  - Added Phase 2b per-TX-column median CMR (44-cell median per TX drive line, clamped to `+/-140`) to cancel rolling OLED scan bands without hiding fingertips or palms.
  - Tuned default hysteresis to `press_peak=145 / release_peak=75 / instant_peak=220` (live real finger peak `233..289` confirms on frame 1).
- **Verification**: ASan+UBSan `test_wuji_goodix_hid` 96/96 PASS (including exact live top-left index replay -> 1 instant contact at `~(124,27)`, and `+125` TX-column OLED band cancellation with 0 palm drops) + `test_wuji_usb_cdc` ALL PASS.
- **Artifacts**: `kernel.macho` `61af4fc8f8bbd94fbcf8115cf72e5154f3c2cbd122b09b68f5b1c1e9a5119997`, `payload.img` `144881f80d4b2a1daa78fa30426d2ae11aba0b39e31c20b03d333f8647bd020c`, `boot-r42.img` `9d764f1d9e2ad2b5db052d4d02c306eb04737404a2b8eacce5c59333349b4c45`.

### r43 (2D Row+Col OLED CMR + 4-Edge Gesture Reach + Quiet Boot Without Screen Text Scroll)
- **Live COM4 Diagnosis**: Bright white Home Screen / Safari UI couples horizontal row-wise OLED scan offset (`+108..+118`) onto bottom rows `rx=41..43`, which crossed `rel=79..105` and caused `palm` drops to swallow bottom Home Indicator swipes (while dark Lock Screen stayed `idle_maxd=7`).
- **Implementation (`wuji_goodix_proto.h/.c`, `board.toml`, zero SPI/DMA/USB changes)**:
  - Upgraded Phase 2b to **2D separable median CMR**: per-RX-row median across 28 TX cols (clamped `+/-140`) followed by per-TX-col median across 44 RX rows (clamped `+/-140`), cancelling both horizontal OLED display scan waves / bottom-bezel drift and vertical TX ripples while leaving `3x3` fingers and `7x7` palms untouched.
  - Strengthened 4-edge gesture pull (`192/96` q8-cells) so bottom Home Indicator reaches `Y=2555..2560` and top Control Center reaches `Y=0..5`; tuned default thresholds to `155/95` (`instant=220`).
  - Removed `-v` and `vc-text=1` from iPadOS `board.toml` `kernel_args` so the screen stays quiet without scrolling boot text while `COM4` continues streaming full `msgbufp` kernel logs.
- **Verification**: ASan+UBSan `test_wuji_goodix_hid` 100/100 PASS (including live `+118 rx=41..43` OLED row band cancellation + bottom Home Indicator press `Y>=2520` with 0 palm drops) + `test_wuji_usb_cdc` ALL PASS + `porting-record.py check` 13 areas PASS.
- **Artifacts**: `kernel.macho` `98e89a095fe62603d4e5bc2e035a9bfbc8a6454a506f16bc7fad024ad440d1a1`, `payload.img` `4fd4eaaa81712262f1b0f2809d452e843bf72203e451c514afd9ab24bc52cfd1`, `boot-r43.img` `50fd5902e7bd756135a50c4eabe3b61c4519b027ebbaba7c221cc8518a43f09e`.

### r44 (Fix Quiet-Boot GT9976N S5b ic_info Readiness Race)
- **Live COM4 Evidence**: Removing `-v vc-text=1` eliminated ~400 ms of framebuffer text-scroll latency between `S5` reset release and `S5b` DMA speed probe; `S5b` then read `ic_info (0x10070)` at 101 ms post-reset (`rc=0 rb=0xaa tin=264 rin=264`, `pkt=800100...`) before GT9976N's internal MCU finished populating the `ic_info` checksum, causing `s5b=3` fallback to `bus=gpio`.
- **Fix (`wuji_input_hw.cpp`)**: Extended post-reset settle from `100 ms` -> `250 ms` and added an explicit pre-S5b `ic_info` checksum readiness poll (up to `12x25 ms`) so `S5b` deterministically locks onto `20 MHz GENI_SE_DMA` on quiet boots.
- **Artifacts**: `kernel.macho` `c9cd0502d31772d2969a6b85ee9798b40e9ee120dfb61c94276ced99d8c55e2a`, `payload.img` `64b9699fb7ca3140b232285cec835e981bebf5d7bc2397b51f63148309caa1aa`, `boot-r44.img` `8b03ad06edef287f287eb011155990d20b0e2a928c718e05468645140c6acae8`.
