# SM8850 SoC layer agent guide

Read [SoC support](https://unixnu.com/porting/soc-support) and [device tree](https://unixnu.com/porting/device-tree)
before editing. Every hardware value needs a source: the stock vendor DTB (index 8, Canoe v2)
or a recorded live measurement. Board-specific values (RAM, reserved memory, panel, touch,
keys) belong in the board DTS, not here. Keep peripherals `status = "disabled"` until a
selected component consumes them.
