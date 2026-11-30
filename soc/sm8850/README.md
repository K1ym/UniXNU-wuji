# SM8850 (canoe) local SoC layer

Transition copy carried inside UniXNU-wuji until a reviewed `UniXNU-sm8850-common` exists.
Every address in `dts/sm8850.dtsi` is copied from the TB324ZC vendor DTB
"Canoe v2 SoC" (vendor_boot_a, DTB index 8, msm-id 0x294/0x20000, ZUXOS 2.0.10.262).
Only shared SoC resources live here; RAM, carve-outs and peripherals belong to the board DTS.

Known hazards (live findings):
- TLMM: the vendor DT says `0x0f000000`; the real register block is at `0x0f100000`.
  Reading `0x0f000000` hangs and resets the SoC.
- Do not read the MDSS top block `0x09800000` before its clocks are on.
