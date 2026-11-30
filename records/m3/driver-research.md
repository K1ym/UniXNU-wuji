# M3 driver research notes (2026-11-30, research only, no kernel changes)

## GT9976N touch (Goodix) via QcomGeniSpi

Locked board facts: GT9976N on QUP SE19 SPI @0x1A80000, reset GPIO 7, irq GPIO 158,
panel coordinate space 16000x25600 (100 units/mm over 1600x2560).

UniXNU/drivers/QcomGeniSpi: kernel-built GENI SPI engine driver (GeniSpi.c/h) with a Test
suite. sheng uses it for the Novatek touch (drivers/ShengNovatekTouch): protocol core split
into NvtProtocol.c + NvtTouchCore.c with the firmware blob compiled in separately.
The same split applies to Goodix: GT9976N is NOT Novatek - the protocol layer differs
(Goodix I2C/SPI host protocol, config download for panels, noise suppression, firmware
update path). Reference open implementations:
- linux kernel goodix.c / goodix_gt9xx series (I2C mostly; GT9976N SPI framing differs)
- community GT9976 notes are scarce; expect to adapt the framing from the vendor
  touchscreen kernel driver in the Y700 kernel source or the dtbo-referenced strings.
Open questions for next round: (1) exact SPI mode/max speed and CS GPIO on SE19;
(2) whether GT9976N needs a config/firmware download at init or is flash-preconfigured;
(3) report descriptor format (Goodix capacitive report protocol vs Novatek);
(4) interrupt edge/level config for GPIO158.

## Adreno 840v2 GPU

Locked board facts: gen8-2-1, chipid 0x44050A01, firmware gen80200_* (4 files, sha256
verified in proprietary-files.txt, local copies in git-ignored .cache/firmware/wuji-gpu/).

UniXNU/drivers/Adreno740 (A740/SM8550): full kernel GPU driver - two priority rings,
context switching via executed-table snapshot + GMEM save/restore + preemption postamble,
fence waits, cache maintenance accounting. The gen8 core is a different generation:
A830 (gen8) community work exists in Shad0w23333/Adreno830 and zg7681/NativeAdreno-myron.
Key deltas to evaluate next round:
- CP register layout / SQE packet format changes gen7 -> gen8
- GMU firmware interface (gen80200_* vs a650/a740 gmu fw): boot sequence, HFI version
- SMMU context bank wiring on SM8850 for GPU (cx/vsc streams)
- power policy: cx/gx rail control via rpmh differs from sm8550
The A740 driver skeleton (memory management, fence ring logic, submission validation)
is generation-independent in large parts; the porting cost concentrates in GMU bring-up
and CP packet encoding.
