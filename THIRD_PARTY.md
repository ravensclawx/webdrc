# WebDRC third-party notices

WebDRC by ravensclawx is distributed under [GPL-3.0-or-later](LICENSE). The following components retain their own terms.

| Component | Use and source | Terms |
| --- | --- | --- |
| x264 | Camera encoder, [revision b35605ac](https://code.videolan.org/videolan/x264/-/tree/b35605ace3ddf7c1a5d67a2eb553f034aef41d55). The build applies `third_party/x264-drh-mode.patch` for GamePad video. | Copyright © 2003–2025 x264 project. GPL-2.0-or-later. |
| Emscripten | [Compiler and runtime](https://github.com/emscripten-core/emscripten) for the WebAssembly core | MIT and University of Illinois/NCSA notices |
| Realtek rtw88 | [RTL8822B initialization tables](https://github.com/torvalds/linux/blob/master/drivers/net/wireless/realtek/rtw88/rtw8822b_table.c) and driver code identified by SPDX headers | BSD-3-Clause |
| Realtek adapter firmware | [linux-firmware](https://gitlab.com/kernel-firmware/linux-firmware/-/tree/main/rtw88) supplies the unchanged Wi-Fi adapter binary | Separate Realtek binary redistribution terms |

License texts are in `public/licenses/` and `public/firmware/` in the repository and in `licenses/` and `firmware/` on the deployed site. The adapter firmware notice includes its SHA-256 digest.

The project does not include console firmware, pairing data or console keys.
