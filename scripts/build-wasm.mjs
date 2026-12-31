import { execFileSync } from 'node:child_process';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const ROOT = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const OUT_DIR = path.join(ROOT, 'public', 'wasm');
fs.mkdirSync(OUT_DIR, { recursive: true });

// Locate em++ (portable .tools/emsdk or PATH)
const emsdkRoot = path.join(ROOT, '.tools', 'emsdk');
const emppPath = fs.existsSync(path.join(emsdkRoot, 'upstream', 'emscripten', 'em++'))
  ? path.join(emsdkRoot, 'upstream', 'emscripten', 'em++')
  : 'em++';

const env = { ...process.env };
if (fs.existsSync(emsdkRoot)) {
  const bins = [
    path.join(emsdkRoot, 'upstream', 'emscripten'),
    path.join(emsdkRoot, 'upstream', 'bin'),
    path.join(emsdkRoot, 'node', '24.19.0_64bit', 'bin'),
    path.join(ROOT, '.tools', 'node', 'bin'),
    path.join(ROOT, '.tools', 'python', 'bin'),
  ].filter((p) => fs.existsSync(p));
  env.PATH = `${bins.join(':')}:${env.PATH || ''}`;
  env.EMSDK = emsdkRoot;
  const emPy = path.join(emsdkRoot, 'python', '3.13.3_64bit', 'bin', 'python3');
  if (fs.existsSync(emPy)) env.EMSDK_PYTHON = emPy;
}

const sources = [
  // Air & clocks
  'core/src/air/air.cpp',
  'core/src/air/world_clock.cpp',
  // Chips & ARM926 CPU
  'core/src/chips/serial_flash.cpp',
  'core/src/cpu/arm926/arm926.cpp',
  'core/src/cpu/arm926/arm926_cp15.cpp',
  'core/src/cpu/arm926/arm926_thumb.cpp',
  // Debug
  'core/src/debug/switches.cpp',
  // GamePad hardware
  'core/src/gamepad/camera_encoder.cpp',
  'core/src/gamepad/flash.cpp',
  'core/src/gamepad/gamepad.cpp',
  'core/src/gamepad/i2c.cpp',
  'core/src/gamepad/lcd.cpp',
  'core/src/gamepad/nfc.cpp',
  'core/src/gamepad/soc.cpp',
  'core/src/gamepad/sound.cpp',
  'core/src/gamepad/station.cpp',
  'core/src/gamepad/uart.cpp',
  'core/src/gamepad/uic.cpp',
  'core/src/gamepad/video_decoder.cpp',
  'core/src/gamepad/wifi.cpp',
  // Host & 5 GHz USB Wi-Fi SoftSta (RTL8822BU)
  'core/src/host/audio_jack.cpp',
  'core/src/host/net.cpp',
  'core/src/host/posix.cpp',
  'core/src/host/radio/radio_device.cpp',
  'core/src/host/radio/rtw8822b_tables.cpp',
  'core/src/host/radio/rtw8822bu.cpp',
  'core/src/host/radio/softsta.cpp',
  'core/src/host/radio/usb_sta_bridge.cpp',
  'core/src/host/video/h264_encoder.cpp',
  // Provisioning (flash builder + open-source TVcode v3 IR database + keys)
  'core/src/provision/gamepad_builder.cpp',
  'core/src/provision/keys.cpp',
  'core/src/provision/tvcode_builder.cpp',
  // SoC peripherals
  'core/src/soc/dma.cpp',
  'core/src/soc/interrupt_controller.cpp',
  'core/src/soc/sd_host.cpp',
  'core/src/soc/sound_in.cpp',
  'core/src/soc/spi.cpp',
  'core/src/soc/timer.cpp',
  // Web platform adapters (Emscripten + WebCodecs + WebUSB/WebSerial + pure C++20 crypto)
  'core/web/arm_jit_web.cpp',
  'core/web/crypto_web.cpp',
  'core/web/video_web.cpp',
  'core/web/usb_transport_web.cpp',
  'core/web/usb_peripherals_web.cpp',
  'core/web/wasm_api.cpp',
].map((p) => path.join(ROOT, p));

const exportedFunctions = [
  '_malloc',
  '_free',
  '_vwug_last_error',
  '_vwug_build_gamepad_flash',
  '_vwug_start',
  '_vwug_stop',
  '_vwug_running',
  '_vwug_get_status_json',
  '_vwug_set_input',
  '_vwug_press_sync',
  '_vwug_press_tv',
  '_vwug_set_volume',
  '_vwug_set_headphones',
  '_vwug_set_charger',
  '_vwug_set_battery',
  '_vwug_set_motion',
  '_vwug_motion_at_rest',
  '_vwug_screen_generation',
  '_vwug_screen_ptr',
  '_vwug_copy_screen',
  '_vwug_speaker_ptr',
  '_vwug_speaker_pull',
  '_vwug_mic_push',
  '_vwug_camera_push',
  '_vwug_usb_start',
  '_vwug_usb_stop',
  '_vwug_usb_set_last_channel',
  '_vwug_usb_status_json',
  '_vwug_nfc_start',
  '_vwug_nfc_stop',
  '_vwug_nfc_status_json',
  '_vwug_ir_start',
  '_vwug_ir_stop',
  '_vwug_ir_status_json',
  '_vwug_get_video_bridge_ptr',
  '_vwug_get_usb_bridge_ptr',
  '_vwug_get_usb_rx_offset',
];

const exportedRuntimeMethods = [
  'FS',
  'UTF8ToString',
  'stringToUTF8',
  'lengthBytesUTF8',
  'HEAPU8',
  'HEAP16',
  'HEAP32',
  'HEAPU32',
  'wasmMemory',
];

const x264Dir = path.join(ROOT, '.tools', 'x264-drh-wasm');
const x264Lib = path.join(x264Dir, 'libx264.a');
if (!fs.existsSync(x264Lib)) {
  console.log('[build:wasm] Building patched x264 (drh-mode) for WebAssembly...');
  execFileSync('sh', [path.join(ROOT, 'scripts', 'build-x264-wasm.sh')], { cwd: ROOT, env, stdio: 'inherit' });
}

const outJs = path.join(OUT_DIR, 'gamepad_core.js');
const args = [
  '-std=c++20',
  '-O3',
  '-msimd128',
  '-pthread',
  '-fno-exceptions',
  '-Wno-unused-parameter',
  '-Wno-missing-field-initializers',
  '-DWEBDRC_X264_DRH',
  `-I${path.join(ROOT, 'core', 'src')}`,
  `-I${path.join(ROOT, 'core', 'web')}`,
  `-I${x264Dir}`,
  ...sources,
  x264Lib,
  '-o', outJs,
  '-sMODULARIZE=1',
  '-sEXPORT_ES6=1',
  '-sEXPORT_NAME=createGamePadCore',
  '-sENVIRONMENT=web,worker,node',
  '-sPTHREAD_POOL_SIZE=16',
  '-sPTHREAD_POOL_SIZE_STRICT=0',
  '-sINITIAL_MEMORY=201326592',
  '-sSTACK_SIZE=2097152',
  '-sFORCE_FILESYSTEM=1',
  '-sEXIT_RUNTIME=0',
  `-sEXPORTED_FUNCTIONS=${JSON.stringify(exportedFunctions)}`,
  `-sEXPORTED_RUNTIME_METHODS=${JSON.stringify(exportedRuntimeMethods)}`,
];

console.log(`[build:wasm] Compiling ${sources.length} C++20 sources with Emscripten...`);
const t0 = Date.now();
execFileSync(emppPath, args, { cwd: ROOT, env, stdio: 'inherit' });
const dt = ((Date.now() - t0) / 1000).toFixed(1);
const wasmPath = path.join(OUT_DIR, 'gamepad_core.wasm');
const wasmSize = fs.existsSync(wasmPath) ? (fs.statSync(wasmPath).size / 1024).toFixed(1) : '?';
console.log(`[build:wasm] Done in ${dt}s -> public/wasm/gamepad_core.wasm (${wasmSize} KiB)`);
