# WebDRC core

The ARM926 interpreter runs the GamePad firmware on a dedicated WebAssembly thread. `gamepad.cpp` coordinates the emulated hardware and the display, input, sound and network bridges. `soc.cpp` loads the firmware directly from the flash image.

| Area | Implementation |
| --- | --- |
| CPU | ARM and Thumb interpreter, CP15 and MMU in `../cpu/arm926/` |
| Display | `lcd.cpp` models the 854 × 480 screen and scan timing. The browser decodes video with WebCodecs. |
| Input and power | `uic.cpp` handles SPI commands, controls, sensors, battery state and EEPROM. |
| Network | `wifi.cpp` and `station.cpp` model the radio interface. The WebUSB bridge connects the Wi-Fi driver to an authorized adapter. |
| Media | `sound.cpp` handles playback and capture. `camera_encoder.cpp` uses the patched x264 build. |
| Storage | `flash.cpp` manages flash changes. The web runtime persists them in browser storage. |

The [web adapters](../../web) expose the core to the [browser runtime](../../../src/runtime). See the [project license](../../../LICENSE).

## Battery indicator

The emulator runs the ARM GamePad firmware and models the UIC in C++. The following addresses come from STM8 disassembly of the local flash image’s `UMI_` version `0x58000028`. For this version the partition starts at flash offset `0x265426`. Mapping it at `0x9000` places the reset entry at `0x9080`. The register names follow the [STM8L memory map](https://www.st.com/resource/en/datasheet/stm8l152r8.pdf#page=52) and [timer reference](https://www.st.com/resource/en/reference_manual/rm0031-.pdf).

- **Power on.** At `E074`, a healthy battery selects `AD9B`, which points the first pattern engine at `FC41` and calls `A5E7` for channel 1. The pattern runs once. Its first step reaches full brightness with zero ramp time, holds for 15 × 100 ticks, then ramps to zero over another 15 × 100 ticks. TIM3 setup at `9160` and the interrupt at `D81A` give about 1 ms per tick. The final ramp uses integer PWM steps (`A9DA–AA54`, `ACCB–AD32`).
- **Steady state.** `EB0B` waits for the startup pattern to finish. `E0E2` selects the battery state and `E265` drives the channels. Healthy battery levels 4–6 give off in normal LCD mode, pulsing blue in mode 1 and steady blue in mode 2. Level 3 selects steady red. Levels 1–2 select blinking red. Mode 3 suppresses these indications. Active charging has a separate path at `E20C`.
- **Critical red.** `E2D1` selects channel 2, mode 2. At `C220` the TIM1 prescaler is 64, reload is 64000 and compare is 32000. At a nominal 16 MHz the period is (64 + 1) × (64000 + 1) / 16000000 ≈ 260 ms with equal on and off times. The browser renders that square wave independently of the 10 Hz status updates.
- **Separate Home light.** A local normal boot trace showed an all-zero `0x0C` Home command and no direct `0x08` battery command. The UIC generates the startup pulse internally.

Browser battery percentages are mapped to discrete levels in `bindHostBattery`. They approximate the battery sensor. The firmware receives level 1 when empty and makes its own shutdown decision. The browser falls back to a full battery on AC if the host provides no battery data. Display-off breathing and charging are simplified, and timing has not been measured on physical hardware.
