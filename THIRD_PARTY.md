# Third-party software

MeshDeck OS is primarily **MIT**-licensed (see [LICENSE](LICENSE)).  
It also incorporates or links software under other open-source licenses.  
This file lists those components and how they are used.

## MeshCore (MIT)

- **Project:** [meshcore-dev/MeshCore](https://github.com/meshcore-dev/MeshCore)
- **License:** MIT
- **Use:** Mesh networking stack. Fetched at build time (not vendored in this repository by default).

## Codec2 (LGPL-2.1)

- **Project:** [drowe67/codec2](https://github.com/drowe67/codec2) (Codec 2 by David Rowe and contributors)
- **License:** [GNU Lesser General Public License v2.1](https://www.gnu.org/licenses/old-licenses/lgpl-2.1.html)
- **Full license text in this repo:** [firmware/codec2/COPYING](firmware/codec2/COPYING)
- **Use:** Low-bitrate speech codec for the experimental **voice call** feature.
- **Build flag:** Only linked into **beta** firmware (`MESHDECK_BETA` / `MeshDeck_TDeck_868_beta`). Stable builds do not include Codec2.
- **How it is linked:** Statically compiled into the ESP32 firmware image (normal for PlatformIO / embedded).

### LGPL compliance (how MeshDeck handles it)

1. **Codec2 remains LGPL-2.1.** It is not re-licensed as MIT.  
2. **MeshDeck application code remains MIT.** LGPL does not require the whole firmware to be LGPL.  
3. **Source for Codec2** is provided under `firmware/codec2/` (including `COPYING`) so recipients can obtain the same library version used in the build.  
4. **Recipients can rebuild** the firmware from this repository (see FLASHING.md / build scripts), including substituting or modifying the Codec2 sources under LGPL terms.  
5. **Any modifications to Codec2** made in this tree, if distributed, remain under LGPL-2.1.

If you distribute MeshDeck binaries that include the voice/beta build, you must preserve Codec2 attribution and license notices and ensure the corresponding Codec2 source remains available (as this repository does).

## Twemoji graphics (CC-BY 4.0)

- **Project:** [jdecked/twemoji](https://github.com/jdecked/twemoji) (Twemoji, originally by Twitter, Inc.), release v16.0.1
- **Copyright:** Copyright (c) 2014-2021 Twitter; Copyright (c) 2022-present Jason Sofonia & Justine De Caires (jdecked/twemoji) and other contributors
- **License:** graphics under [Creative Commons Attribution 4.0 International (CC-BY 4.0)](https://creativecommons.org/licenses/by/4.0/)
- **Use:** The colour emoji drawn in chat and in the emoji picker. About 550 of the 72x72 PNGs are scaled down to 10 and 18 px and stored in flash as RGB565 + 4-bit alpha in `firmware/ui/EmojiData.h`.
- **Changes:** scaled down and converted to a different pixel format; nothing else.
- **Regenerate:** `python3 tools/gen_emoji.py` (needs Pillow and network access; downloads the PNGs from the release above and Unicode's `emoji-data.txt`).

## MeshCore Open reaction emoji list (MIT)

- **Project:** [zjs81/meshcore-open](https://github.com/zjs81/meshcore-open)
- **License:** MIT
- **Use:** The order of the emoji in its compact `r:HASH:INDEX` reaction format (`MCO_REACT` in `firmware/ui/EmojiData.h`, from `lib/widgets/emoji_picker.dart`), so MeshDeck can read reactions sent from that app. The 16-bit reaction hash in `firmware/ui/Reactions.cpp` follows its `reaction_helper.dart`.

## Other dependencies

| Component | License | Notes |
|-----------|---------|--------|
| [Natural Earth](https://www.naturalearthdata.com/) map data | Public domain | Built-in / `.mdm` offline map |
| [OpenStreetMap](https://www.openstreetmap.org/copyright) | ODbL | NewMaps `.mdv` packs (`tools/gen_newmap.py`) |
| [qrcodegen](https://github.com/nayuki/QR-Code-generator) | MIT | QR display |
| [Unicode emoji data](https://www.unicode.org/Public/16.0.0/ucd/emoji/) | Unicode License v3 | Build-time only: which emoji need U+FE0F (`tools/gen_emoji.py`) |
| Arduino / ESP-IDF / PlatformIO libs | Various | Resolved at build time via PlatformIO |

## Questions

For license questions about MeshDeck application code, see [LICENSE](LICENSE).  
For Codec2 itself, see [firmware/codec2/COPYING](firmware/codec2/COPYING) and the upstream project.
