#!/usr/bin/env python3
"""Bind an owned concrete backend to the unchanged original Legacy lifecycle."""
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys
from kernel_target import ARCH, IOS_VERSION, TRIPLE
if ARCH != 'arm64' or IOS_VERSION.split('.')[0] != '17':
    raise SystemExit('The legacy display ABI builder only supports arm64 iOS 17. '
                     'Its fixed original addresses and class layout are not qualified for iOS 26.')
ROOT=Path(__file__).resolve().parents[1];OUT=ROOT/'build/native-legacy-display';OUT.mkdir(parents=True,exist_ok=True)
sys.path.insert(0,str(ROOT/'kits/XnuPrelink'))
from native_prelink import macho,backed_offset,exports
sys.path.insert(0, str(Path(__file__).resolve().parent))
def run(cmd,**kw):return subprocess.check_output([str(x) for x in cmd],timeout=90,**kw)
def require(v,why):
    if not v:raise SystemExit(why)
def sha(p):return hashlib.sha256(Path(p).read_bytes()).hexdigest()
print(run(['python3',ROOT/'scripts/audit-mobile-graphics-legacy.py'],text=True),end='')
audit=json.loads((ROOT/'build/display-analysis/mobile-graphics-legacy-abi.json').read_text())
pure=audit['abstract_slots'];methods=audit['methods']
header='''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Opaque ABI storage for the exact original class, not source-level access
// to its private fields. The actual original metadata supplies its full
// Framebuffer/Service/IOService ancestry. Only qualified base prototypes may
// be called from source; opaque entries are original dispatch targets only.
#pragma once
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
struct OriginalLegacySwapRequest;
// Original state request (skip/requested and skip/powered word pairs, then the changed flag) taken by the state setter.
struct OriginalLegacyStateRequest {uint32_t skipRequested,requested,skipPowered,powered;uint8_t changed;uint8_t pad[11];};
// Original field offsets: vsync client queue in the display; rectangles, layer masks (updated, disabled, background),
// options, dimensions and surfaces in a swap request.
static constexpr unsigned kLegacyVsyncClients=5592;
static constexpr unsigned kRequestRect0=17,kRequestRect1=81,kRequestMasks=792,kRequestOptions=804,kRequestDims=816,kRequestSurfaces=2624;
// Backend leaves: pure original slots the owned backend implements only as guards.
#define NATIVE_LEGACY_LEAVES(LEAF) LEAF(211) LEAF(245) LEAF(246) LEAF(306) LEAF(307) LEAF(338) LEAF(345)
class IOMobileFramebufferLegacy : public IOService {
 OSDeclareAbstractStructors(IOMobileFramebufferLegacy)
 unsigned char originalPrivate[0x18a0-sizeof(IOService)];
public:
 // Both fields are qualified by the complete original slot-249 getter.
 // This modifies this object's own mode state, never a vtable or executable.
 void installBootDimensions(uint32_t width,uint32_t height) {
  *reinterpret_cast<uint32_t *>(reinterpret_cast<unsigned char *>(this)+5808)=width;
  *reinterpret_cast<uint32_t *>(reinterpret_cast<unsigned char *>(this)+5812)=height;
 }
 const OriginalLegacySwapRequest *pendingSwapRequest() const {
  const OriginalLegacySwapRequest *request=nullptr;
  memcpy(&request,reinterpret_cast<const unsigned char *>(this)+5480,sizeof(request));return request;
 }
 const OriginalLegacySwapRequest *queuedAfter(const OriginalLegacySwapRequest *request) const {
  if(!request)return nullptr;
  const OriginalLegacySwapRequest *next=nullptr;
  memcpy(&next,reinterpret_cast<const unsigned char *>(request)+2960,sizeof(next));return next;
 }
 // The real normal scanout backend removes its pending head before calling
 // slot 295. Slot 312 is a discard path (terminal state 8), not presentation.
 // The queue is a tail queue (head at +5480, tail pointer at +5488, each request's next at +2960 and previous-link at +2968): taking the head
 // moves the next request, if a client already queued one behind it (int-132: swap 3 arrived during swap 2's GPU copy and the old
 // single-entry form refused to retire swap 2, so every wait on it stayed busy), up to the head. The original queue's reference
 // moves to the current-swap slot for the original completion body.
 bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *request) {
  auto self=reinterpret_cast<unsigned char *>(this);
  auto bytes=reinterpret_cast<const unsigned char *>(request);
  const void *current=nullptr,*head=nullptr,*tail=nullptr,*next=nullptr,*previous=nullptr;
  memcpy(&current,self+5472,8);memcpy(&head,self+5480,8);memcpy(&tail,self+5488,8);
  if(!request || current || head!=request)return false;
  memcpy(&next,bytes+2960,8);memcpy(&previous,bytes+2968,8);
  if(previous!=self+5480)return false;
  if(next) {
   const void *link=self+5480;
   memcpy(const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(next))+2968,&link,8);
  } else if(tail!=bytes+2960)return false;
  memcpy(self+5472,&request,8);
  if(next) {memcpy(self+5480,&next,8);}
  else {const void *empty=nullptr,*emptyTail=self+5480;memcpy(self+5480,&empty,8);memcpy(self+5488,&emptyTail,8);}
  return true;
 }
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 void systemWillShutdown(IOOptionBits) override;
 IOService *probe(IOService *,SInt32 *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn newUserClient(task_t,void *,UInt32,IOUserClient **) override;
 IOReturn setPowerState(unsigned long,IOService *) override;
'''
for i in range(168,358):
    if i==184:header+=' virtual bool isMainDisplay();\n'
    elif i==188:header+=' virtual IOReturn getDotPitch(uint32_t *);\n'
    elif i==213:header+=' virtual IOReturn supportedFrameInfo(uint32_t,uint32_t *,char *,uint32_t *)=0;\n'
    elif i==249:header+=' virtual void getDisplayDimensions(uint32_t *,uint32_t *);\n'
    elif i==290:header+=' virtual void kickSwapQueue();\n'
    elif i==296:header+=' virtual bool validateSwap(const OriginalLegacySwapRequest *);\n'
    elif i==295:header+=' virtual void completeCurrentSwap();\n'
    elif i==337:header+=' virtual IOReturn collectCompletionReports(uint32_t,void *,uint32_t *,uint32_t)=0;\n'
    elif i==288:header+=' virtual bool startHardware();\n'
    elif i==354:header+=' virtual int applyStateRequest(OriginalLegacyStateRequest *,bool);\n'
    elif i==301:header+=' virtual bool getRefreshAttributes(uint64_t *,bool);\n'
    elif i in pure:header+=f' virtual __attribute__((noreturn)) void opaque{i}()=0;\n'
    else:header+=f' virtual __attribute__((deprecated("Unclassified ABI: never call from source"))) void opaque{i}();\n'
header+='};\nstatic_assert(sizeof(IOMobileFramebufferLegacy)==0x18a0,"Actual original instance extent");\n'
(OUT/'OriginalLegacyFramebufferABI.h').write_text(header)
print(run(['python3',ROOT/'scripts/build-arm-driver.py','NativeLegacyDisplay'],text=True),end='')
obj=OUT/'NativeLegacyDisplay.o';raw=obj.read_bytes();image=macho(raw)
st=next(p for c,p,_ in image['commands'] if c==2);sy,count,strings,_=struct.unpack_from('<4I',raw,st+8);symbols=[]
for i in range(count):
    ix,kind,section,_,va=struct.unpack_from('<IBBHQ',raw,sy+i*16)
    symbols.append((raw[strings+ix:raw.index(b'\0',strings+ix)].decode(),va,kind))
vtable=next(va for name,va,_ in symbols if name=='__ZTV19NativeLegacyDisplay');relocations={}
for segment in image['segments']:
    for sec in segment['sections']:
        if sec['va']<=vtable<sec['va']+sec['size']:
            ro,rc=struct.unpack_from('<2I',raw,sec['command_offset']+56)
            for i in range(rc):
                offset,bits=struct.unpack_from('<2I',raw,ro+i*8)
                if bits>>27&1 and bits>>28==0 and bits>>25&3==3:relocations[sec['va']+offset]=symbols[bits&0xffffff][0]
compiled=[relocations.get(vtable+16+i*8) for i in range(358)]
require(all(compiled) and vtable+16+358*8 not in relocations,'Exact owned 358-entry vtable')
candidate=ROOT/'build/xnu-prelink/native-owner-mobile-graphics-candidate.macho'
if not candidate.exists():  # pruned: same fallback as scripts/audit-mobile-graphics-legacy.py (identical original family executable)
    later=sorted((ROOT/'build/xnu-prelink').glob('native-owner-ufs-cpu-desktop-*-candidate.macho'),key=lambda f:f.stat().st_mtime)
    require(later,'No reference candidate available');candidate=later[-1]
old=candidate.read_bytes();old_image=macho(old)
names={n:v for v,group in exports(old,old_image).items() for n in group}
def read(va,n):
    at=backed_offset(old_image['segments'],va,n,len(old));return old[at:at+n]
bindings={'__ZN25IOMobileFramebufferLegacyC2EPK11OSMetaClass':0xfffffff0057865cc,
          '__ZN25IOMobileFramebufferLegacyD2Ev':0xfffffff005786618,
          '__ZN25IOMobileFramebufferLegacy10gMetaClassE':0xfffffff006b35940,
          '__ZTV25IOMobileFramebufferLegacy':int(audit['legacy_vptr'],16)-16}
owned=[];native=[]
for i,name in enumerate(compiled):
    expected=int(methods[i]['address'],16)
    if name.startswith(('__ZN19NativeLegacyDisplay','__ZNK19NativeLegacyDisplay')):
        owned.append(i);require(i in (0,1,7,14,84,86,87,141,155,184,188,288,290,296,301) or i in pure,'Only qualified own methods and guarded leaves override')
    elif '25IOMobileFramebufferLegacy' in name:
        require(i not in pure,'No unresolved original abstract backend target');bindings[name]=expected
    else:
        require(i<168 and names.get(name)==expected,'Actual inherited native base symbol '+str(i));native.append(i)
require(owned==sorted([0,1,7,14,84,86,87,141,155,184,188,288,290,296,301]+pure),'Exact owned method set')
undefined={n for n,_,k in symbols if k==1 and 'IOMobileFramebufferLegacy' in n}
require(undefined==set(bindings),'All and only actual original-class imports qualified')
# Exact original IOSurface getters, independently observed through the real
# original swap request. These aliases call original code; no object layout
# is substituted and no original method/vtable is patched.
for name,address,field,wide in [
    ('descriptor',0xfffffff004b9ead0,48,True),('width',0xfffffff004b9ebbc,88,True),
    ('height',0xfffffff004b9ebc4,96,True),('stride',0xfffffff004b9ebd4,104,True),
    ('allocation',0xfffffff004b9ebfc,144,True),('format',0xfffffff004b9ebac,128,False),
    ('planes',0xfffffff004b9ebf4,152,False)]:
    expected=(0xf9400000 if wide else 0xb9400000)|((field//(8 if wide else 4))<<10)
    require(read(address,8)==struct.pack('<2I',expected,0xd65f03c0),'Exact original surface getter '+name)
    bindings['_native_legacy_surface_'+name]=address
# The original display-refresh notification sender (self, timestamp, continuous host time, frame interval): it sends the six-word
# vsync message (type 5) to every client entry queued at +5592, the tail queue that selector 72's registration (slot 208) fills at
# +5512 + type*16. The platform subclass that normally calls it on each panel vblank is not part of this port.
require(read(0xfffffff005796720,16)==bytes.fromhex('ff0302d1fd7b07a9fdc30191a0831ff8') and
        read(0xfffffff005796830,4)==bytes.fromhex('08ed4af9') and
        read(0xfffffff00579685c,16)==bytes.fromhex('e2230091c3008052240080521684ff97') and
        read(0xfffffff005795fbc,4)==bytes.fromhex('0ab182d2'),
        'Original vsync sender, its +5592 queue and six-word drop-allowed async send')
bindings['_native_legacy_vsync_notify']=0xfffffff005796720
# Slot 301 fills the six refresh words that setDisplayRefreshProperties publishes as IOMFBDisplayRefresh (minimum interval, its mach
# time, maximum interval, its mach time, step, its mach time; intervals in 32.32 seconds): the generic body fixes the minimum at
# 0x04444444 (1/60 s), and the render server paces its display timer by it.
require(int(methods[301]['address'],16)==0xfffffff00579ea5c and read(0xfffffff00579ea68,8)==bytes.fromhex('888888d28888a0f2') and
        read(0xfffffff00579ec54,4)==bytes.fromhex('08b544f9'),
        'Original slot-301 refresh words with the 1/60 s minimum, called by setDisplayRefreshProperties')
# setDisplayRefreshProperties itself (self): fills the six words through slot 301 and publishes them as IOMFBDisplayRefresh. Nothing in
# the family calls it (the platform subclass does), so without it the render server falls back to its own 1/60 s heartbeat.
require(read(0xfffffff00579ebb8,16)==bytes.fromhex('ff0302d1fd7b07a9fdc30191a0031ff8') and
        read(0xfffffff00579ed54,16)==bytes.fromhex('086540f90173ff90218c0c9100013fd6'),
        'Original setDisplayRefreshProperties publishing IOMFBDisplayRefresh through setProperty')
bindings['_native_legacy_set_refresh_properties']=0xfffffff00579ebb8
# Both protected destructors/constructors must follow the exact original chain.
def branch(pc):
    word=struct.unpack('<I',read(pc,4))[0];require(word&0xfc000000==0x94000000,'Actual protected base call')
    value=word&0x3ffffff;return pc+4*(value-(1<<26) if value&(1<<25) else value)
require(branch(0xfffffff0057865fc)==0xfffffff00577b510 and branch(0xfffffff005786630)==0xfffffff00577b55c,
        'Original protected Legacy C2/D2 really call their original Service bases')
# Actual caller passes only self at slot 288 and tests bit zero of w0.
require(read(0xfffffff005787ef8,16)==bytes.fromhex('080040f9088144f900013fd6e0000037'),
        'Original bool start_hardware() call and result check')
getter=int(methods[249]['address'],16)
for offset,field in [(0x30,5808),(0x58,5812)]:
    require(struct.unpack('<I',read(getter+offset,4))[0]==0xb9400000|((field//4)<<10)|(8<<5)|8,
            'Actual original width/height getter fields')
require(int(methods[295]['address'],16)==0xfffffff005795b88 and
        read(0xfffffff005795b98,16)==bytes.fromhex('e00740f9280080520101001272d3ff97'),
        'Actual original slot-295 passes true to the normal current completion body')
require(read(0xfffffff00578aa7c,24)==bytes.fromhex('080040f9084545f9030080d2e20303aa0400805200013fd6'),
        'Original completion calls optional report slot 337 with null outputs and zero limit')
require(read(0xfffffff005777e9c,16)==bytes.fromhex('080040f908e142f900013fd6c0000036'),
        'Original isMainDisplay dispatch uses only self and tests boolean bit zero')
asm=OUT/'original-bindings.S';asm.write_text(''.join(f'.globl {name}\n.set {name}, {va:#x}\n' for name,va in sorted(bindings.items())))
sdk=run(['xcrun','--sdk','iphoneos','--show-sdk-path'],text=True).strip()
run(['xcrun','clang','-target',TRIPLE,'-isysroot',sdk,'-c',asm,'-o',OUT/'original-bindings.o'])
late = OUT / 'NativeLegacyDisplay.late.o'
import sys as _sys
_sys.path.insert(0, str(ROOT / 'scripts'))
from macho_late_init import late_init_object
late_init_object(obj, late, '__GLOBAL__sub_I_NativeLegacyDisplay.cpp')
def code(data, info):
    sec = next(s for g in info['segments'] for s in g['sections'] if s['name'] == '__text')
    return data[sec['fileoff']:sec['fileoff'] + sec['size']]
require(code(raw, image) == code(late.read_bytes(), macho(late.read_bytes())), 'Only owned initializer section registration changes')
# Build and bundle real NativeLegacyDisplay + NativeGOPPresenter + AppleKeyStoreState probes for wuji r8.
def compile_kernel_cpp(src, dst):
    recipe_path = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
    record = json.loads(recipe_path.read_text().strip().rstrip(','))
    args = record['arguments']
    cmd = []
    i = 0
    while i < len(args):
        v = args[i]
        if v == record['file']:
            cmd.append(str(src))
        elif v == '-o':
            cmd.extend(['-o', str(dst)])
            i += 1
        elif v in ('-MF', '-MJ'):
            i += 1
        elif v in ('-MD', '-MP') or v.startswith(('-g', '-W')):
            pass
        elif v == '-Xclang' and i + 1 < len(args) and args[i + 1].startswith('-W'):
            i += 1
        else:
            cmd.append(v)
        i += 1
    cmd += [
        '-g0', '-O2', '-Wall', '-Wextra', '-Werror', '-mgeneral-regs-only',
        '-Wno-unused-parameter', '-Wno-missing-designated-field-initializers',
        '-Wno-c99-designator', '-Wno-reorder-init-list',
        '-Wno-deprecated-enum-enum-conversion', '-Wno-unnecessary-virtual-specifier',
        '-I', str(ROOT / '.cache/xnu-work/osfmk'),
        '-I', str(ROOT / 'drivers/GopFramebuffer'),
    ]
    res = subprocess.run(cmd, cwd=record['directory'], capture_output=True, text=True)
    if res.returncode != 0:
        raise SystemExit(f'compile failed for {src}:\n{res.stdout}\n{res.stderr}')

# 1. NativeGOPPresenter (late-inited)
print(run(['python3', ROOT / 'scripts/build-arm-driver.py', 'NativeGOPPresenter'], text=True), end='')
gop_obj = ROOT / 'build/native-gop-presenter/NativeGOPPresenter.o'
gop_late = ROOT / 'build/native-gop-presenter/NativeGOPPresenter.late.o'
late_init_object(gop_obj, gop_late, '__GLOBAL__sub_I_NativeGOPPresenter.cpp')

# 2. AppleKeyStoreState / NativeKeyStoreEvents (late-inited)
print(run(['python3', ROOT / 'scripts/build-arm-driver.py', 'AppleKeyStoreState'], text=True), end='')
aks_obj = ROOT / 'build/apple-key-store-state/NativeKeyStoreEvents.o'
aks_late = ROOT / 'build/apple-key-store-state/NativeKeyStoreEvents.late.o'
late_init_object(aks_obj, aks_late, '__GLOBAL__sub_I_NativeKeyStoreEvents.cpp')

# 3. Board probe C++ objects (real LegacyDisplayProbe & KeyStoreProbe)
scripts_dir = Path(__file__).resolve().parent
probe_src = scripts_dir / 'wuji_legacy_display_probe.cpp'
keystore_src = scripts_dir / 'wuji_keystore.cpp'
stub_src = scripts_dir / 'wuji_display_stubs.c'
probe_obj = OUT / 'wuji_legacy_display_probe.o'
keystore_obj = OUT / 'wuji_keystore.o'
stub_obj = OUT / 'wuji_display_stubs.o'
compile_kernel_cpp(probe_src, probe_obj)
compile_kernel_cpp(keystore_src, keystore_obj)
subprocess.run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', stub_src, '-o', stub_obj,
                '-g0', '-O2', '-fno-builtin', '-w'], check=True)

# 4. Wuji r28: 21H461-qualified IOHIDDevice bridge (WujiHidInput.late.o) + Goodix GT9976N + QcomGeniSpi + Buttons
hid_ref = None
for cand in [
    ROOT / 'build/xnu-prelink/native-owner-ufs-cpu-desktop-v9-hid-init-candidate.macho',
    *sorted((ROOT / 'build/xnu-prelink').glob('*.macho'), key=lambda f: f.stat().st_mtime, reverse=True),
    ROOT.parent / 'kernel/kernel.macho',
]:
    if not cand.exists():
        continue
    cb = cand.read_bytes()
    cm = macho(cb)
    try:
        backed_offset(cm['segments'], 0xfffffff005d045c0, 207 * 8, len(cb))
        hid_ref = cand
        break
    except Exception:
        continue
require(hid_ref is not None, 'No 21H461 prelinked reference candidate containing IOHIDDevice ABI')
hb = hid_ref.read_bytes()
hm = macho(hb)
def hread(a, n):
    at = backed_offset(hm['segments'], a, n, len(hb))
    return hb[at:at + n]
hnames = {n: a for a, ns in exports(hb, hm).items() for n in ns}
hid_vptr = 0xfffffff005d045c0
hid_methods = struct.unpack('<207Q', hread(hid_vptr, 207 * 8))
hid_base = struct.unpack('<168Q', hread(hnames['__ZTV9IOService'] + 16, 168 * 8))
hid_changed = [i for i in range(168) if hid_methods[i] != hid_base[i]]
require(hid_changed == [0, 1, 7, 12, 14, 21, 23, 76, 81, 82, 86, 87, 91, 92, 93, 101, 132, 140],
        'Exact 21H461 IOHIDDevice base overrides')
require([i for i, a in enumerate(hid_methods) if a == hnames['___cxa_pure_virtual']] == [180],
        'Exact 21H461 IOHIDDevice 207-slot abstract vtable')
require(hread(0xfffffff004ad94f8, 0x20) == bytes.fromhex('fd7bbfa9fd0300912bd90094489100f008011791080000f9fd7bc1a8c0035fd6'),
        'Exact 21H461 IOHIDDevice C2')
require(hid_methods[181] == 0xfffffff004add0c4 and
        hread(0xfffffff004add110, 28) == bytes.fromhex('680240f9081543f9e00313aae20316aae30315aae40314aa00013fd6'),
        'Exact 21H461 IOHIDDevice handleReport')

hid_hdr = '''// Generated from qualified 21H461 IOHIDFamily prelinked image; opaque private storage only.
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/IOMemoryDescriptor.h>
class IOHIDDevice : public IOService {
 OSDeclareAbstractStructors(IOHIDDevice)
 unsigned char originalPrivate[0xd0-sizeof(IOService)];
public:
 using IOService::setProperty;
 IOReturn Dispatch(IORPC) override;
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 bool setProperty(const OSSymbol *,OSObject *) override;
 bool willTerminate(IOService *,IOOptionBits) override;
 IOReturn configureReport(IOReportChannelList *,IOReportConfigureAction,void *,void *) override;
 IOReturn updateReport(IOReportChannelList *,IOReportUpdateAction,void *,void *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 bool handleOpen(IOService *,IOOptionBits,void *) override;
 void handleClose(IOService *,IOOptionBits) override;
 bool handleIsOpen(const IOService *) const override;
 bool matchPropertyTable(OSDictionary *,SInt32 *) override;
 IOReturn message(UInt32,IOService *,void *) override;
 IOReturn newUserClient(task_t,void *,UInt32,OSDictionary *,IOUserClient **) override;
'''
for i in range(168, 207):
    if i == 171: hid_hdr += ' virtual OSString *newTransportString() const;\n'
    elif i == 173: hid_hdr += ' virtual OSString *newProductString() const;\n'
    elif i == 180: hid_hdr += ' virtual IOReturn newReportDescriptor(IOMemoryDescriptor **) const=0;\n'
    elif i == 181: hid_hdr += ' virtual IOReturn handleReport(IOMemoryDescriptor *,unsigned,IOOptionBits);\n'
    else: hid_hdr += f' virtual __attribute__((deprecated("Unqualified prototype"))) void opaque{i}();\n'
hid_hdr += '};\nstatic_assert(sizeof(IOHIDDevice)==0xd0,"Original IOHIDDevice size");\n'
(OUT / 'OriginalHidDeviceABI.h').write_text(hid_hdr)

def compile_kernel_cpp_extra(src, dst, extra_inc):
    recipe_path = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
    record = json.loads(recipe_path.read_text().strip().rstrip(','))
    args = record['arguments']
    cmd = []
    i = 0
    while i < len(args):
        v = args[i]
        if v == record['file']:
            cmd.append(str(src))
        elif v == '-o':
            cmd.extend(['-o', str(dst)])
            i += 1
        elif v in ('-MF', '-MJ'):
            i += 1
        elif v in ('-MD', '-MP') or v.startswith(('-g', '-W')):
            pass
        elif v == '-Xclang' and i + 1 < len(args) and args[i + 1].startswith('-W'):
            i += 1
        else:
            cmd.append(v)
        i += 1
    cmd += [
        '-g0', '-O2', '-Wall', '-Wextra', '-Werror', '-mgeneral-regs-only',
        '-Wno-unused-parameter', '-Wno-missing-designated-field-initializers',
        '-Wno-c99-designator', '-Wno-reorder-init-list',
        '-Wno-deprecated-enum-enum-conversion', '-Wno-unnecessary-virtual-specifier',
        '-I', str(ROOT / '.cache/xnu-work/osfmk'),
        '-I', str(OUT),
        '-I', str(scripts_dir),
    ] + extra_inc
    res = subprocess.run(cmd, cwd=record['directory'], capture_output=True, text=True)
    if res.returncode != 0:
        raise SystemExit(f'compile failed for {src}:\n{res.stdout}\n{res.stderr}')

hid_src = scripts_dir / 'wuji_hid_input.cpp'
hid_obj = OUT / 'wuji_hid_input.o'
hid_late = OUT / 'wuji_hid_input.late.o'
compile_kernel_cpp_extra(hid_src, hid_obj, [])

hraw = hid_obj.read_bytes()
hom = macho(hraw)
hst = next(p for c, p, _ in hom['commands'] if c == 2)
hsy, hcnt, hstr, _ = struct.unpack_from('<4I', hraw, hst + 8)
hsyms = []
for i in range(hcnt):
    ix, kind, sec, _, va = struct.unpack_from('<IBBHQ', hraw, hsy + i * 16)
    hsyms.append((hraw[hstr + ix:hraw.index(b'\0', hstr + ix)].decode(), va, kind))
hvt = next(va for name, va, _ in hsyms if name == '__ZTV12WujiHidInput')
hrel = {}
for seg in hom['segments']:
    for sec in seg['sections']:
        if sec['va'] <= hvt < sec['va'] + sec['size']:
            ro, rc = struct.unpack_from('<2I', hraw, sec['command_offset'] + 56)
            for i in range(rc):
                off2, bits = struct.unpack_from('<2I', hraw, ro + i * 8)
                if bits >> 27 & 1 and bits >> 28 == 0 and bits >> 25 & 3 == 3:
                    hrel[sec['va'] + off2] = hsyms[bits & 0xffffff][0]
hcompiled = [hrel.get(hvt + 16 + i * 8) for i in range(207)]
require(all(hcompiled) and hvt + 16 + 207 * 8 not in hrel, 'Compiled exact 207-slot WujiHidInput vtable')
hbindings = {
    '__ZN11IOHIDDeviceC2EPK11OSMetaClass': 0xfffffff004ad94f8,
    '__ZN11IOHIDDeviceD2Ev': 0xfffffff004ad9518,
    '__ZN11IOHIDDevice10gMetaClassE': 0xfffffff006ae6fa0,
    '__ZTV11IOHIDDevice': hid_vptr - 16,
}
howned = []
for i, name in enumerate(hcompiled):
    if name.startswith(('__ZN12WujiHidInput', '__ZNK12WujiHidInput')):
        howned.append(i)
    elif '11IOHIDDevice' in name:
        hbindings[name] = hid_methods[i]
    else:
        require(i < 168 and hnames.get(name) == hid_methods[i], f'Inherited IOService method mismatch slot {i}')
print('WujiHidInput owned slots:', [(i, hcompiled[i]) for i in howned])
require(howned == [0, 1, 7, 14, 21, 86, 87, 91, 171, 173, 180], f'Unexpected WujiHidInput owned slots: {howned}')
hundef = {n for n, _, k in hsyms if k == 1 and '11IOHIDDevice' in n}
require(hundef == set(hbindings), f'IOHIDDevice bindings mismatch: {hundef ^ set(hbindings)}')
hasm = OUT / 'hid-original-bindings.S'
hasm.write_text(''.join(f'.globl {n}\n.set {n}, {a:#x}\n' for n, a in sorted(hbindings.items())))
hid_bind_obj = OUT / 'hid-original-bindings.o'
run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', hasm, '-o', hid_bind_obj])
late_init_object(hid_obj, hid_late, '__GLOBAL__sub_I_wuji_hid_input.cpp')

proto_src = scripts_dir / 'wuji_goodix_proto.c'
proto_obj = OUT / 'wuji_goodix_proto.o'
subprocess.run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', proto_src, '-o', proto_obj,
                '-g0', '-O2', '-fno-builtin', '-mgeneral-regs-only', '-Wall', '-Wextra', '-Werror'], check=True)

geni_dir = ROOT / 'drivers/QcomGeniSpi'
geni_src = geni_dir / 'GeniSpi.c'
geni_obj = OUT / 'GeniSpi.o'
subprocess.run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', geni_src, '-o', geni_obj,
                '-g0', '-O2', '-fno-builtin', '-mgeneral-regs-only', '-I', str(geni_dir)], check=True)

input_hw_src = scripts_dir / 'wuji_input_hw.cpp'
input_hw_obj = OUT / 'wuji_input_hw.o'
compile_kernel_cpp_extra(input_hw_src, input_hw_obj, ['-I', str(geni_dir)])

usb_proto_src = scripts_dir / 'wuji_usb_cdc_proto.c'
usb_proto_obj = OUT / 'wuji_usb_cdc_proto.o'
subprocess.run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', usb_proto_src, '-o', usb_proto_obj,
                '-g0', '-O2', '-fno-builtin', '-mgeneral-regs-only', '-Wall', '-Wextra', '-Werror'], check=True)

usb_cdc_src = scripts_dir / 'wuji_usb_cdc.cpp'
usb_cdc_obj = OUT / 'wuji_usb_cdc.o'
compile_kernel_cpp_extra(usb_cdc_src, usb_cdc_obj, [])
print('PASS: WujiHidInput + GT9976N + QcomGeniSpi + DWC3 USB CDC-ACM compiled cleanly')

# --- Phase 4A (r45): SM8850 Adreno 840v2 (gen8-2-1) S0..S8 kernel driver + pinned gen80200_* firmware ---
import concurrent.futures as _cf
def _find_up(rel):
    for base in [scripts_dir, ROOT, *ROOT.parents]:
        for cand in (base / rel, base / 'UniXNU-wuji' / rel):
            if cand.is_dir():
                return cand
    return ROOT / rel
a840_dir = _find_up('scripts/adreno840')
require(a840_dir.is_dir(), f'adreno840 driver dir missing: {a840_dir}')

gpu_out = OUT / 'adreno840'
gpu_out.mkdir(parents=True, exist_ok=True)
smmu_kit = ROOT / 'kits/ArmSmmu4K'
pm4_kit  = ROOT / 'kits/AdrenoPM4'
require(smmu_kit.is_dir() and pm4_kit.is_dir(), 'UniXNU ArmSmmu4K / AdrenoPM4 kits missing')

a840_inc = [
    '-I', str(scripts_dir),
    '-I', str(a840_dir),
    '-I', str(a840_dir / 'platform/sm8750'),
    '-I', str(smmu_kit),
    '-I', str(pm4_kit),
    '-I', str(ROOT / '.cache/xnu-work/osfmk'),
    '-DWUJI_ENABLE_S9_METAL=1',
    '-Wno-unused-parameter', '-Wno-unused-function', '-Wno-c99-designator', '-Wno-reorder-init-list',
    '-Wno-deprecated-enum-enum-conversion', '-Wno-unnecessary-virtual-specifier',
    '-Wno-sign-conversion', '-Wno-shorten-64-to-32',
]

a840_cpp_files = [
    a840_dir / f for f in [
        'NativeAdrenoSubmit.cpp', 'NativeAdrenoRing.cpp', 'NativeAdrenoVm.cpp',
        'NativeAdrenoMemory.cpp', 'NativeAdrenoCpu.cpp', 'NativeAdrenoSmmuMemory.cpp',
        'NativeAdrenoSmmuContext.cpp', 'NativeAdrenoGmuContext.cpp', 'NativeAdrenoGpuContext.cpp',
        'NativeAdrenoGmuMemory.cpp', 'NativeAdrenoTimer.cpp', 'NativeAdrenoPwrup.cpp',
        'NativeAdrenoFirmware.cpp', 'NativeAdrenoSha256.cpp', 'NativeAdrenoKernelTime.cpp',
        'Adreno830Status.cpp', 'Adreno830Start.cpp', 'A830Smmu.cpp', 'A830GmuFirmware.cpp',
        'A830Gmu.cpp', 'A830Votes.cpp', 'A830Hfi.cpp', 'A830Cp.cpp', 'A830Zap.cpp',
        'A830Irq.cpp', 'A830Fence.cpp', 'A830SelfTest.cpp', 'A830PowerState.cpp',
        'A830Recovery.cpp', 'A830Dcvs.cpp',
        'NativeAdrenoClient.cpp', 'NativeAdrenoUserClient.cpp', 'NativeAdrenoPublish.cpp',
    ]
] + [scripts_dir / 'wuji_gpu_board.cpp', scripts_dir / 'wuji_scmi_cpufreq.cpp']

a840_c_files = [
    a840_dir / 'platform/sm8750' / f for f in [
        'Sm8750GpuPower.c', 'Sm8750Rpmh.c', 'Sm8750Scm.c', 'Sm8750SocInfo.c',
        'Sm8750AossQmp.c', 'Sm8750Llcc.c', 'Sm8750Tsens.c',
    ]
] + [pm4_kit / 'AdrenoPM4.c', scripts_dir / 'wuji_scmi_cpufreq_proto.c'] + sorted(p for p in smmu_kit.glob('ArmSmmu4K*.c'))

c_recipe_path = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/bsd_init.o.json'
c_record = json.loads(c_recipe_path.read_text().strip().rstrip(','))

def _compile_c_kernel(src_dst):
    src, dst = src_dst
    args = c_record['arguments']
    cmd, i = [], 0
    while i < len(args):
        v = args[i]
        if v == c_record['file']:
            cmd.append(str(src))
        elif v == '-o':
            cmd.extend(['-o', str(dst)])
            i += 1
        elif v in ('-MF', '-MJ'):
            i += 1
        elif v in ('-MD', '-MP') or v.startswith(('-g', '-W')):
            pass
        elif v == '-Xclang' and i + 1 < len(args) and args[i + 1].startswith('-W'):
            i += 1
        else:
            cmd.append(v)
        i += 1
    cmd.extend(a840_inc)
    subprocess.run(cmd, cwd=c_record['directory'], check=True)
    return dst

def _compile_cpp_kernel(src_dst):
    src, dst = src_dst
    compile_kernel_cpp_extra(src, dst, a840_inc)
    return dst

cpp_jobs = [(p, gpu_out / (p.stem + '.o')) for p in a840_cpp_files]
c_jobs   = [(p, gpu_out / (p.stem + '.c.o')) for p in a840_c_files]

with _cf.ThreadPoolExecutor(max_workers=16) as _pool:
    a840_objs = list(_pool.map(_compile_cpp_kernel, cpp_jobs)) + list(_pool.map(_compile_c_kernel, c_jobs))

# Embed pinned real wuji gen80200_* firmware images (page aligned, SHA-256 verified, never in Git)
fw_dir = _find_up('.cache/firmware/wuji-gpu')
fw_pins = [
    ('gen80200_gmu.bin', 'native_adreno_firmware_image',     114231, '259c6a9f3b59333da4d99a966dc313853b571989b35022464ceb38e9aaef4e8c'),
    ('gen80200_sqe.fw',  'native_adreno_sqe_firmware_image', 121172, '1f1c7bae8050a9910902ec42b3d741ff3a68bc21114dea966a502ade2a9b606d'),
    ('gen80200_aqe.fw',  'native_adreno_aqe_firmware_image',  25880, 'ed7916ca84e663d63fa94b0d40cc8c222e362e6cff860c539a8cca30d3721b68'),
    ('gen80200_zap.mbn', 'native_adreno_zap_image',           12288, '218140bf234184d45a03558793c863b5d66dde7a6c20d0d0d3c067d8ab8e425b'),
]
fw_asm_lines = ['.section __DATA,__const']
for fname, sym, exp_len, exp_sha in fw_pins:
    fp = fw_dir / fname
    require(fp.is_file(), f'Missing pinned wuji GPU firmware: {fp}')
    raw_fw = fp.read_bytes()
    require(len(raw_fw) == exp_len and hashlib.sha256(raw_fw).hexdigest() == exp_sha,
            f'Firmware digest mismatch for {fp}: got len={len(raw_fw)} sha={hashlib.sha256(raw_fw).hexdigest()}')
    lbl = '_' + sym
    fw_asm_lines += [
        '.p2align 12', f'.globl {lbl}', f'{lbl}:',
        f'.incbin {json.dumps(str(fp.resolve()))}',
        f'{lbl}_end:', '.p2align 3', f'.globl {lbl}_size', f'{lbl}_size:', f'.quad {lbl}_end-{lbl}',
    ]
fw_asm = gpu_out / 'wuji_gpu_firmware.S'
fw_asm.write_text('\n'.join(fw_asm_lines) + '\n')
fw_obj = gpu_out / 'wuji_gpu_firmware.o'
subprocess.run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', fw_asm, '-o', fw_obj], check=True)
a840_objs.append(fw_obj)

# Stage S9 AGXAccelerator (late-init subclass of audited 21H461 IOAcceleratorES;
# __mod_init_func stripped so it never runs before IOGPUFamily loads!)
agx_src = a840_dir / 'NativeAdrenoAccelerator.cpp'
require(agx_src.is_file(), f'Missing {agx_src}')
agx_obj = gpu_out / 'NativeAdrenoAccelerator.o'
agx_late = gpu_out / 'NativeAdrenoAccelerator.late.o'
compile_kernel_cpp_extra(agx_src, agx_obj, a840_inc)
araw = agx_obj.read_bytes()
aom = macho(araw)
ast = next(pos for c, pos, _ in aom['commands'] if c == 2)
aat, acnt, astr, _ = struct.unpack_from('<4I', araw, ast + 8)
asyms = []
for k in range(acnt):
    ix, kind, _, _, va = struct.unpack_from('<IBBHQ', araw, aat + k * 16)
    asyms.append((araw[astr + ix:araw.index(b'\0', astr + ix)].decode(), va, kind))
agx_bindings = {
    '__ZN15IOAcceleratorESC2EPK11OSMetaClass': 0xfffffff004bd3b20,
    '__ZN15IOAcceleratorESD2Ev':               0xfffffff004bd3b64,
    '__ZN15IOAcceleratorES10gMetaClassE':      0xfffffff006aeb688,
}
agx_undef = {n for n, _, k in asyms if k == 1 and '15IOAcceleratorES' in n}
require(agx_undef == set(agx_bindings), f'IOAcceleratorES bindings mismatch: {agx_undef ^ set(agx_bindings)}')
agx_asm = gpu_out / 'agx-original-bindings.S'
agx_asm.write_text(''.join(f'.globl {n}\n.set {n}, {a:#x}\n' for n, a in sorted(agx_bindings.items())))
agx_bind_obj = gpu_out / 'agx-original-bindings.o'
run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', agx_asm, '-o', agx_bind_obj])
late_init_object(agx_obj, agx_late, '__GLOBAL__sub_I_NativeAdrenoAccelerator.cpp')
a840_objs.extend([agx_late, agx_bind_obj])
print(f'PASS: SM8850 Adreno 840v2 S0..S10 ({len(a840_objs)} objects incl. AGXAccelerator late-init + 4 pinned gen80200_* blobs) compiled cleanly')

archive = OUT / 'libNativeLegacyDisplay.late.a'
archive.unlink(missing_ok=True)
subprocess.run([
    'xcrun', 'libtool', '-static', '-o', archive,
    late, OUT / 'original-bindings.o', gop_late, probe_obj, aks_late, keystore_obj, stub_obj,
    hid_late, hid_bind_obj, proto_obj, geni_obj, input_hw_obj, usb_proto_obj, usb_cdc_obj,
    *a840_objs,
], check=True)
early = OUT / 'libNativeLegacyDisplay.a'
early.unlink(missing_ok=True)
subprocess.run(['xcrun', 'libtool', '-static', '-o', early, obj, OUT / 'original-bindings.o'], check=True)

report = {
    'source_sha256': {
        'drivers/GopFramebuffer/NativeLegacyDisplay.cpp': sha(ROOT / 'drivers/GopFramebuffer/NativeLegacyDisplay.cpp'),
        'drivers/GopFramebuffer/NativeGOPPresenter.cpp': sha(ROOT / 'drivers/GopFramebuffer/NativeGOPPresenter.cpp'),
        'drivers/AppleKeyStoreState/NativeKeyStoreEvents.cpp': sha(ROOT / 'drivers/AppleKeyStoreState/NativeKeyStoreEvents.cpp'),
    },
    'candidate_sha256': audit['candidate_sha256'],
    'compiled_object_sha256': sha(obj),
    'late_object_sha256': sha(late),
    'archive_sha256': sha(archive),
    'early_archive_sha256': sha(early),
    'vtable_slots': 358,
    'abstract_slots': pure,
    'scope': 'wuji r8: NativeLegacyDisplay + NativeGOPPresenter + AppleKeyStoreState with real board probes',
}
(OUT / 'build-report.json').write_text(json.dumps(report, indent=1) + '\n')
print('wuji r8 legacy display + keystore archive:', archive)
