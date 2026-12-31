![WebDRC — A virtual GamePad for the web.](docs/webdrc.jpg)

# WebDRC

Use your browser as a Wii U GamePad. Play with the on-screen controls, a keyboard or a connected controller. Your console runs the game.

**Tested on real hardware.** WebDRC has been paired with a Wii U and used for gameplay with a USB Wi-Fi adapter.

[Open WebDRC](https://ravensclawx.github.io/webdrc/) · [Get started](#get-started) · [Compatible adapters](#compatible-adapters) · [Build locally](#build-locally) · [Contribute](CONTRIBUTING.md)

## Get started

[Open WebDRC](https://ravensclawx.github.io/webdrc/) in Chrome or Edge on your computer. You can try the GamePad on its own. To play on your console, you’ll also need a [compatible USB Wi-Fi adapter](#compatible-adapters).

1. **Make it yours.** Choose Light, Dark or System to match your computer. On-screen controls are on by default.
2. **Choose what to connect.** Plug in your adapter, select **Allow** and choose it from the list. You can skip this step and connect later in Settings. Only allow access to the camera, microphone, NFC or infrared if you plan to use them.
3. **Install the GamePad firmware.** Choose your region, enter your Wii U common key and select **Download & install**. If you already have `flash.bin` and `uic_eeprom.bin`, select **Import files** and choose both files together.
4. **Turn it on.** Select **Done**, then press **Power**. The screen stays off until you press it.

## Pair with your console

When you see **Adapter connected**, you’re ready to pair.

1. Open the GamePad pairing screen on your Wii U.
2. When the symbols appear on your TV, press the small red **Sync** button in WebDRC.
3. Tap the matching symbols on the GamePad in the order shown on your TV.

| Light | Dark |
| --- | --- |
| ![Light controls with the LCD off](docs/light.png) | ![Dark controls with the LCD off](docs/dark.png) |

## Controls

Tap or click the screen. Drag a stick to move it, or double-click it to press it. To change shortcuts or hide the on-screen buttons, open **Settings → Controls**. Hold **Power** to turn off the GamePad.

| Control | Default keys |
| --- | --- |
| D-pad | W, A, S, D |
| A, B, X, Y | L, K, I, J |
| L, R, ZL, ZR | Q, E, 1, 2 |
| Start, Select, Home | Enter, Backspace, H |
| Left and right stick clicks | Z, C |

## Compatible adapters

You’ll need a separate 5 GHz USB Wi-Fi adapter to pair with your console. Your computer’s built-in Wi-Fi won’t work for pairing.

Check the model and version printed on your adapter. Some versions look identical but use different chips.

| Brand | Models WebDRC recognizes |
| --- | --- |
| ASUS | USB-AC53 Nano, USB-AC55 B1, USB-AC58 |
| D-Link | DWA-181, DWA-182 D1 |
| Edimax | EW-7822ULC, EW-7822UTC |
| Linksys | WUSB6400M |
| NETGEAR | A6150 |
| Realtek | RTL8822BU |
| TP-Link | Archer T3U, Archer T3U Plus, Archer T4U v3 |
| TRENDnet | TEW-808UBM |

Don’t see yours? [Suggest an adapter](https://github.com/ravensclawx/webdrc/issues/new?template=wifi-adapter.yml) or [add it for review](CONTRIBUTING.md).

## Privacy

WebDRC saves your firmware, settings and pairing information in your browser. Clearing site data removes them. You can change device permissions in your browser’s site settings.

If you download firmware, the firmware server receives the file requests. Your common key stays in your browser, where WebDRC uses it to decrypt the files. If you import your own files, you don’t need a server or a key.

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

The automated tests check TypeScript, setup and device permissions. They simulate USB transfers. Testing with a physical adapter and console is a separate step.

To test startup, power, pairing screens and storage, set `WEBDRC_GAMEPAD_DIR` to a private folder containing `flash.bin` (32 MiB) and `uic_eeprom.bin` (2 KiB). Then run `npm run test:e2e`.

## Hosting

The [Pages workflow](.github/workflows/pages.yml) builds the site from `main`. Select **GitHub Actions** in the repository’s Pages settings. The site uses a service worker for cross-origin isolation and may reload once on first visit.

For other hosts, serve `dist/` over HTTPS. The local server provides a firmware relay at `/nus`. The official WebDRC site connects to a [Cloudflare Worker](worker/nus-relay.js) automatically. If you host your own copy, you can import files or deploy a relay with `npx wrangler deploy --config worker/wrangler.toml` and enter its HTTPS address under **Firmware server**. Never include a common key in the files you publish.

## Credits and license

Created by [ravensclawx](https://github.com/ravensclawx). WebDRC is an independent project with no affiliation with Nintendo. Console firmware and keys are not included.

[GPL-3.0-or-later](LICENSE) · [Third-party notices](THIRD_PARTY.md)
