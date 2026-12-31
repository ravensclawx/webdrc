![WebDRC — A virtual GamePad for the web.](docs/webdrc.jpg)

WebDRC runs Wii U GamePad firmware in your browser. Use the touchscreen, keyboard or a connected controller. You can explore the GamePad on its own, or pair it with a Wii U using a supported USB Wi-Fi adapter. Games run on the console.

[Setup](#setup) · [Compatible adapters](#compatible-adapters) · [Build locally](#build-locally) · [Contribute](CONTRIBUTING.md)

## Setup

1. Open WebDRC in a desktop browser. Use Chrome or Edge for USB access.
2. Choose **System**, **Light** or **Dark**. On-screen controls start enabled.
3. To pair a console, plug in an adapter and choose **Allow**. Camera, microphone, NFC and infrared access are optional. Choose **Continue** to leave any device unconfigured.
4. Select **Import files** and choose your own `flash.bin` (32 MiB) and `uic_eeprom.bin` (2 KiB) together. To use the download option instead, select your region and enter your Wii U common key. Static sites also require a [firmware relay](#hosting).
5. Choose **Done**. The screen stays black until you press **Power**.

To pair, open the GamePad pairing screen on your console. When the symbols appear, press **Sync** in WebDRC and follow the prompts. **Adapter connected** means the USB adapter is active. Console pairing is a separate step.

| Light | Dark |
| --- | --- |
| ![Light controls with the LCD off](docs/light.png) | ![Dark controls with the LCD off](docs/dark.png) |

## Controls

Tap or click the LCD to send touch input. Drag either stick to move it and double-click to press it. Hold **Power** to turn the GamePad off. Open **Settings → Controls** to remap keys or hide the on-screen buttons.

| Control | Default keys |
| --- | --- |
| D-pad | W, A, S, D |
| A, B, X, Y | L, K, I, J |
| L, R, ZL, ZR | Q, E, 1, 2 |
| Start, Select, Home | Enter, Backspace, H |
| Left and right stick clicks | Z, C |

## Compatible adapters

WebDRC uses a dedicated 5 GHz USB Wi-Fi adapter to communicate with the console. Built-in Wi-Fi cannot replace it. Check the hardware revision before choosing an adapter.

| Brand | Models recognized by the driver |
| --- | --- |
| ASUS | USB-AC53 Nano, USB-AC55 B1, USB-AC58 |
| D-Link | DWA-181, DWA-182 D1 |
| Edimax | EW-7822ULC, EW-7822UTC |
| Linksys | WUSB6400M |
| NETGEAR | A6150 |
| Realtek | RTL8822BU |
| TP-Link | Archer T3U, Archer T3U Plus, Archer T4U v3 |
| TRENDnet | TEW-808UBM |

The [driver table](core/src/host/radio/rtw8822bu_ids.h) determines which USB devices appear in the picker. If your model is missing, [suggest an adapter](https://github.com/ravensclawx/webdrc/issues/new?template=wifi-adapter.yml) or [submit a change](CONTRIBUTING.md).

## Privacy

Firmware, settings and pairing data stay in this browser’s storage for the site. If you use the download option, WebDRC saves the common key locally and decrypts the files in the browser. The relay receives firmware requests. Importing your files requires neither a relay nor a key.

Use a browser profile you trust. Clearing site data removes the installation and pairing information. To revoke a device permission, use your browser’s site settings. Keep keys, firmware, pairing data and device identifiers out of public reports.

## Build locally

Install Node.js 22, Git, Make and Emscripten 7.0.5. Activate the Emscripten environment so `em++`, `emconfigure` and `emmake` are on your path. The first build fetches [x264](THIRD_PARTY.md) and applies the included camera encoder patch.

```sh
git clone https://github.com/ravensclawx/webdrc.git
cd webdrc
npm ci
npm run build
npm run dev
```

Open [localhost](http://127.0.0.1:8090/). Run `npm run build:web` after interface changes. Changes to the [emulator core](core/src/gamepad/README.md) require `npm run build`.

### Tests

```sh
npx playwright install chromium
npm test
```

The default suite checks TypeScript, onboarding, simulated permissions and USB communication. To exercise boot, power, pairing screens and storage, set `WEBDRC_GAMEPAD_DIR` to a private directory containing your two firmware files, then run `npm run test:e2e`. Hardware pairing needs a physical console and adapter.

## Hosting

The [Pages workflow](.github/workflows/pages.yml) builds the site from `main`. Select **GitHub Actions** in the repository’s Pages settings. The site uses a service worker for cross-origin isolation and may reload once on first visit.

For other hosts, serve `dist/` over HTTPS. The local server provides a firmware relay at `/nus`. On static hosting, import files or deploy the optional [relay worker](worker/nus-relay.js) separately and enter its HTTPS URL under **Firmware server**. No common key belongs in a deployment.

## Credits and license

Created by [ravensclawx](https://github.com/ravensclawx). WebDRC is an independent project with no affiliation with Nintendo. Console firmware and keys are not included.

[GPL-3.0-or-later](LICENSE) · [Third-party notices](THIRD_PARTY.md)
