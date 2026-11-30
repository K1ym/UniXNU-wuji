# M3-r3 analysis: errno 8 at /sbin/launchd + path forward (2026-12-01)

## 1. What "errno 8" actually means (verified against this tree)

xnu errno.h: ENOEXEC = 8 ("Exec format error"), distinct from EBADEXEC=85 / EBADARCH=86 / EBADMACHO=88.
load_init_program_at_path -> execve -> exec_activate_image at kern_exec.c:2366-2367:
**if (error == -1) error = ENOEXEC** — no image activator accepted the file.
In exec_mach_imgact (kern_exec.c:1191) the only -1 returns are exactly two checks:

    if ((mach_header->magic != MH_MAGIC) && (mach_header->magic != MH_MAGIC_64)) error = -1
    if (mach_header->filetype != MH_EXECUTE) error = -1

So: the kernel opened /sbin/launchd successfully (ENOENT would be 2) but the bytes it read for the
header are not Mach-O magic / not an executable. Architecture grading (86), bad macho structure (88),
generic load failures (85), and a missing dyld at /usr/lib/dyld (ENOENT=2) are all numerically ruled out.

## 2. Ruled out by evidence

- arm64e vs arm64 grading: grade_binary failure yields EBADARCH=86, not 8 (SM8850 v9 cores report v8E anyway).
- missing SystemOS dyld: /usr/lib/dyld is a real file in the OS root volume (the cryptex holds the
  shared cache, not the linker). Absence would be ENOENT=2.
- trust cache / cs signing: those flow through LOAD_FAILURE(85)/psignal paths.
- UFS small-block corruption: GPT, manifest, and the whole APFS btree walked fine through the same
  strategy path, multi-KiB nodes included.

## 3. Ranked hypotheses

### H1 (strong): the first file-content read of the boot hits decmpfs compression.
iPadOS ships many binaries compressed in the root FS (pudding/e5: "decmpfs type 4"). Decompression is
inside the APFS kext read path, and /sbin/launchd is the FIRST file whose content is ever read in
this boot (everything before was metadata/btree). If decompression misfires — large 64 KiB units hit
a strategy/bounce defect, or pager primitives not yet exercised — the header bytes are compressed
garbage -> magic mismatch -> ENOEXEC.
Decisive tests:
 (a) offline: decompress /sbin/launchd from the OS window with apfs-decmpfs tooling; if it is NOT
     compressed at all, H1 dies.
 (b) device: one-line kprintf in get_macho_vnode printing the first 16 bytes read of the exec vnode.

### H2 (medium): strategy multi-block copyout mis-slices for an unaligned pattern btree never hits.
VerifiedRoot authenticates bytes before copyout, so corruption would have to be in the in_block slice
math. Host tests cover it; nothing found.

### H3 (low): exec reads bypass decmpfs entirely (raw compressed bytes). Same family as H1; the H1(a)
test gates it.

## 4. Regardless of cause: SystemOS + boot-manifest are the next hard gates anyway

Even if launchd parses tomorrow, the dyld shared cache (SystemOS cryptex) and the mount-exit-66
boot-manifest gate are directly ahead. Both are implemented in the plan below NOW; if ENOEXEC
persists afterwards, test H1(b) answers in one shot.

## 5. Implementation plan

### Step 1 — bridge functions in wuji_ufs.c (strong symbols)
- native_verified_block_root_authorized(dev_t) -> wuji_ufs_root_authorized (exists)
- native_verified_block_volume_device(uuid, &dev, path, len): map SystemOS UUID 8846FE78… -> /dev/wujiufs1
  (minor 1), require win[1].valid && wuji_vr[1].authenticated
- native_verified_block_manifest_sha384(dev, uuid, out48): return the authenticated envelope sha384
  (wuji_vr[i].envelope_sha384) for that device/uuid

### Step 2 — SystemOS prelaunch mount, WITHOUT touching XNU_OWNER_* macros
The upstream chain CACHE_MOUNT<-CACHE_STARTUP<-BOOT_MANIFEST<-ROOT_TRUST<-(VIRTIO||SOURCE_STORAGE) is
a cascade we cannot and should not satisfy. Instead: implement wuji_mount_systemos_prelaunch() in the
device patch, called from bsd/kern/kern_exec.c inside load_init_program() before the init loop,
using the documented user-mount ABI copied from offline-owner-systemos-mount.patch:
  type "apfs", path "/private/preboot", flags MNT_RDONLY, device "/dev/wujiufs1",
  0x150-byte payload (spec ptr + mount flags + mode=1 + anon owner 99).
Verify afterwards: mount present, apfs fstype, readonly, dev==wujiufs1, authenticated window 1.
Fail closed otherwise.

### Step 3 — wuji_publish_boot_manifest() in wuji_ufs.c
1:1 port of offline-owner-boot-manifest.patch body (self-contained):
SHA384("VerifiedRoot.OwnerBootSet.v1" + role1+OS-envelope-sha384 + role2+SystemOS-envelope-sha384),
publish to /chosen/boot-manifest-hash with overwrite guards and read-back verification. This is what
launchd's /sbin/mount phase needs to not exit 66 (vermeer/sirius records).

### Step 4 — data.dbr (/private/var, read-write) — memdisk path, not NativeRamBlock
Facts: payload.py copies --data-ramdisk to Payloads/scratch-data.img and emits initrd; ADT carries a
RAMDisk/PackedRAMDisk mapping; DarwinBoot loads it into DRAM. xnu's BSD memdisk (bsd/dev/memdev.c,
standard in every build) exposes /dev/md0 from memory. XNU_OWNER_DATA_MOUNT's non-ramblock upstream
path uses exactly mdevlookup(0)/mdevgetrange(0). So:
 (a) produce packed data.dbr in the cloud (DBRDISK1);
 (b) ship as Payloads/scratch-data.img — SIZE QUESTION: 3 GiB cannot fit the 64 MiB payload FAT.
     The real artifact is a compressed/packed seed; measure the actual built size. If it exceeds
     payload capacity, it must be streamed from userdata or payload size_mib raised — decision after
     measuring the real file;
 (c) kernel memdisk exposes /dev/md0;
 (d) implement wuji_data_mount in kern_exec (same mount ABI, no flags, /private/var, verify apfs rw);
 (e) NativeRamBlock/IOStorageFamily deferred to M4.

### Step 5 — display/userspace
vc-text=1 can stay while text is useful; GopFramebuffer takes the panel once the compositor starts
(writes are harmless). No extra ADT properties needed beyond current. Drop vc-text for final graphics
validation (or keep -v for debug).

## 6. Immediate actions
1. Implement steps 1-3 in device patch, rebuild kernel+payload, boot-test.
2. If ENOEXEC persists: one-line kprintf in get_macho_vnode (first 16 bytes) — instant answer.
3. Parallel offline: decompress /sbin/launchd from OS window to settle H1.
