# Anki&Read · Metalio S31

Custom reading and offline flashcard firmware adapted from open-source kiikoread for **Metalio E-INK4 Plus / ESP32-S31** (**V1.5, 34-pin E0470A14-AF** hardware). Keeps the internal `Kiikoread_Metalio_S31` project identifier for direct TF-card OTA compatibility with existing kiikoread installations; not an official Metalio release.

[简体中文](README.md) · [Web installer](https://burner.cloudzao.com/zh/registry)

## Features & Enhancements (v1.0.2)

Built on top of upstream `wegooo-cell/Metalio-S31-kiikoread` with offline Anki, MOBI/AZW3 support, hardware BQ27220 fuel gauging, battery-life optimizations, and a Modern Card UI refresh:

- **Modern Card UI Refresh**:
  - Unified Home, Pure-Text Bookshelf, Anki, and Settings around crisp `16–24px` rounded 2px bordered cards, capsule status pills, and solid-black primary CTAs; pure-text bookshelf cards show format pills and progress bars while skipping slow cover wipes for fast opening.

- **Offline Anki Flashcards (`app_anki`)**:
  - Home dashboard entry card and deck selector scanning `/sdcard/anki` & `/sdcard` with quick-resume and per-deck learned/due counters.
  - **FSRS-4.5** (default, configurable `85% / 90% / 95%` target retention) and classic **SM-2** schedulers, plus minute-level learning steps (`2m/15m`, `2m/8m/20m`, `5m/30m`, instant) with a 30-minute Learn Ahead window, UTC+8 midnight daily rollover, an extra-study (+20 new cards) button on the completion screen, distinct card-read retry handling, and automatic deck file-handle suspend/reopen across sleep/wake SD unmounts.
  - Enlarged front-only word typography (`104px`, auto-fit), enlarged **Show Answer** box (tap inside to reveal, tap outside to speak word), enlarged meaning/example typography with `4096`-byte meaning and `1024`-byte example support and automatic multi-page pagination (`52px` core meaning, `42px` dictionary/examples; swipe, tap, or key paging), an enlarged `72px` top-left back icon, and configurable **2×2 grid / 1×4 column** Anki rating cards with unified white styling and interval previews above each button.
  - Offline 16 kHz IMA-ADPCM word audio playback via S31 UART1 + I2S0 + NS4150B PA, with side volume-key control, top-right **Sound X%** tap cycling in `25%` steps without triggering speech, and per-deck mute toggle.
  - Undo stack, learning statistics view (today's progress, mastery breakdown, 7-day forecast), and configurable bottom capacitive key modes (`Home/Paging` default vs `Answer + Again/Good/Easy` where Left=Again, Mid=Good, Right=Easy).
  - PC converter [tools/apkg_to_kiiko.py](tools/apkg_to_kiiko.py) converts `.apkg` decks + audio into `.kanki` files for TF card `/anki/` (see guide below; do not redistribute copyrighted `.apkg`/`.kanki` decks).
- **MOBI / AZW3 / AZW Ebook Support**:
  - Added native DRM-free `.mobi`, `.azw3`, and `.azw` parsing integrated across bookshelf scanning, TOC navigation, cover extraction, File Manager opening, Wi-Fi transfer, and crash recovery.
- **Hardware BQ27220 Gauge, Lock Clock & Battery-Life Optimizations**:
  - Switched battery percentage estimation to the hardware **TI BQ27220 CEDV** gauge (configured for the 4.4V / 2000mAh cell), improving low-battery (< 20%) accuracy and eliminating sudden drops.
  - Enabled **ESP-IDF DFS (`40–320 MHz`)**, relaxed idle touch/PMU/SD polling, and auto-switched lock-screen clock updates to every 5 minutes during `00:00–07:00` or after 30 minutes of standby.
  - Optional **Landscape Clock Lock Screen** (default off) with Chinese weekdays, live battery indicator, and lifetime total reading time; also enlarged reading-time typography on the home dashboard.
  - Four shutdown choices (`Immediate / Light 10m / Light 30m / Never`) and updated auto-lock options (`1m / 10m / 30m / Off`).
- **Key Bindings, Categorized Settings & Pure-Text Bookshelf**:
  - **Power / AI Key Customization**: Popup list picker in Settings (supporting short-press page turn) and fixed lock-wake key reliability.
  - **6-Category Settings Menu**: Reorganized Settings into 6 submenu categories across two groups, and removed online OTA.
  - Improved FT6336U touch responsiveness (`Lift Up` capture, idle fallback polling, shared-I2C glitch holdover, full reader-margin tap coverage, and short-drag tap tolerance).
  - **Pure-Text Bookshelf (Default)**: Uses the 3×3 grid with crisp white text cards, format badges, and progress bars while skipping slow graphical cover wipes.

### TF Card Update Guide (Recommended)

> **Prerequisite**: Your device must already have a compatible **kiikoread Metalio S31 base** installed. If you are still on stock vendor firmware, install Anki&Read first via the [CloudZao Burner Registry](https://burner.cloudzao.com/zh/registry) or a full 4-file serial flash — **never flash a single application `.bin` to `0x0`**.

1. **Download the update binary**: Download `Metalio-S31-update.bin` from [Releases](https://github.com/g4h/Metalio-S31-kiikoread/releases) (or rename `kiikoread-metalio47-1.0.2.bin` to `Metalio-S31-update.bin`; for first-time flashing from stock vendor firmware, use `anki-read-metalio47-1.0.2-merged-0x0.bin` at `0x0`).
2. **Copy to TF card root**: Place `Metalio-S31-update.bin` in the root directory of your TF card (`/sdcard/Metalio-S31-update.bin`, not inside a subfolder).
3. **Insert TF card**: Ensure sufficient battery (> 30% recommended) and insert the TF card into the device.
4. **Open System Update**: On the device, go to **Settings → System Update → TF Card Update** (tap **Re-check TF card** if not detected immediately).
5. **Confirm install**: Once the target version (e.g. `1.0.2`) appears, tap **Install TF Update**, then confirm **Confirm TF Update**.
6. **Wait for reboot**: Flashing takes a short while — **do not power off or remove the TF card** during flashing. The device reboots automatically into the updated OTA slot while preserving books, fonts, Anki progress (`.kprog`), and settings.

### Creating & Installing Anki Decks (.kanki)

> **Ready-to-use sample deck**: You can download [`coca20000.kanki`](https://github.com/g4h/Metalio-S31-kiikoread/releases/download/v1.0.2/coca20000.kanki) (~197 MB, includes offline audio) directly from [Releases (v1.0.2)](https://github.com/g4h/Metalio-S31-kiikoread/releases/tag/v1.0.2) and copy it into `/anki/` on your TF card (`/sdcard/anki/coca20000.kanki`) to start studying immediately under **Home → Anki**.

1. **Prepare an `.apkg` deck**: In Anki Desktop, select your deck and choose **File → Export**, format **Anki Deck Package (`.apkg`)**; check **Include media** if you want offline word pronunciation audio.
2. **Install Python dependencies on PC** (Python 3.10+):
   ```bash
   pip install av numpy
   ```
3. **Convert `.apkg` to `.kanki`**:
   ```bash
   python tools/apkg_to_kiiko.py input.apkg output.kanki

   # Optional flags:
   # --name "Display Name"   Override deck title on device (<= 31 UTF-8 bytes)
   # --limit 100             Convert only the first N notes for quick testing
   python tools/apkg_to_kiiko.py input.apkg coca20000.kanki --name "COCA 20000"
   ```
   The converter strips HTML tags, extracts word/phonetic/meaning/example fields, and transcodes embedded MP3/OGG/WAV clips into 16 kHz mono IMA-ADPCM audio inside a single `.kanki` file.
4. **Where to place `.kanki` on the TF card**:
   - **Recommended path**: Create an `anki` folder in the TF card root and copy `.kanki` files into **`/anki/`** (device path `/sdcard/anki/xxx.kanki`, e.g. `E:\anki\coca20000.kanki`).
   - **Other auto-scanned paths**: `/Anki/` and the TF card root `/` are also scanned automatically; tap **Refresh** on the Anki deck list after adding new files.
   - **Sidecar files**: `<deck>.kanki.kprog` (learning progress), `<deck>.kanki.kcfg` (deck settings), and `/sdcard/anki/.last_deck` (last opened deck) are created automatically beside your deck — keep `.kprog` and `.kcfg` when backing up or migrating TF cards.
5. **Open on device**: Go to **Home → Anki** and select your deck, or tap any `.kanki` file directly inside **File Manager**.
6. **Copyright notice**: Only convert decks for personal study; do not redistribute copyrighted `.apkg` or `.kanki` files in public repositories.

### Acknowledgments

Special thanks to the original authors and upstream projects that made this possible:
- **[wegooo-cell](https://github.com/wegooo-cell)**, original author of [Metalio-S31-kiikoread](https://github.com/wegooo-cell/Metalio-S31-kiikoread) and [read-pico-reader](https://github.com/wegooo-cell/read-pico-reader), for the kiikoread reader architecture and E-Ink waveform engineering.
- **[CloudZao/Metalio-E-INK4-Plus](https://github.com/CloudZao/Metalio-E-INK4-Plus)** for the official Metalio S31 hardware, audio, and sleep reference implementation.
- **FSRS (open-spaced-repetition)** for the open-source spaced repetition scheduling research.

## Current official release: rc104

- [Web installer and version selection](https://burner.cloudzao.com/zh/registry)
- [rc104 application, TF/USB packages and SHA-256](https://github.com/wegooo-cell/read-pico-reader/releases/tag/metalio-s31-v0.3.3-rc104)
- [Changelog](docs/CHANGELOG.md) · [Board and build documentation](docs/BOARDS.md)

Official binaries remain archived in the shared release repository; this repository maintains Metalio S31 sources. Older test Releases here are previews. Metalio and Pico use separate chip targets, power drivers, waveforms and partitions; their images are not interchangeable.

### TXT navigation

TXT recognizes numbered Chinese/English headings (including canonical Roman Chapter/Part numbers), Markdown headings at levels1–3, conventional prologues/extras/appendices, consistent long separators, and conservatively sequenced numeric headings. Heading boundaries reject obvious prose/invalid numeral tokens. A bounded leading Contents/目录 list is excluded only when the body independently provides at least two headings; ambiguous list-only documents remain usable. Rules were compared with [txtautotoc](https://github.com/cchenhen/txtautotoc); its whole-file Lua parser is not embedded. Long or indented titles do not need to fit the legacy40-byte label. Locations are allocated in1KiB pages with a hard16384-entry/128KiB cap; only eight titles are cached and body text remains segmented. On allocation/candidate exhaustion, retain legacy navigation and its existing file/segment limits. The first open streams the source; subsequent opens validate a checksummed index. Missing/unwritable caches do not prevent indexing.

Visible TXT navigation targets offsets inside the original reading segments, preserving existing chapter-based progress and bookmark IDs without rewriting books. Rules apply to both boards; encoding backends retain their existing capabilities (UTF8/GBK on both and UTF16 onS31).

### English wrapping

Horizontal TXT/EPUB reading uses bounded Liang/TeX en-US pattern hyphenation and per-line cubic word-space badness. Normal body lines stretch or shrink actual spaces, leaving letter spacing unchanged; paragraph endings retain natural width. Pattern cuts preserve at least two original letters before and three after, with a break penalty favoring well-spaced whole words. This is a line-local method, not full paragraph-wide Knuth–Plass. Apostrophes, nonbreaking joins, acronyms and non-ASCII words keep conservative wrapping; unrecognized or over63-byte tokens use safe emergency wrapping. The approximately54KiB read-only pattern table stays in flash, with no SD access or heap allocation for matching. Both boards share the rule and retain original text/progress/bookmark offsets; reflow may change page counts. Vertical typography is unchanged.

## Features

- Settings → Shelf style adds **Liquid glass bookshelf**: nine opaque covers, thin refractive rails and subtle ledges. Retains existing styles and each board's refresh policy; no extra settling refresh. Style selection persists across restart and settings backup.
- Home, bookshelf, file manager and settings; EPUB/TXT reading and embedded images.
- Imported TTF/OTF system and reading fonts, a128-entry catalogue, weight and antialiasing controls.
- S31 warm/cool frontlight, fine low-brightness adjustment, vibration, AI-key shortcuts and BLE page turners.
- Wi-Fi, hotspot and USB file transfer, browser flashing and online OTA with GitHub Pages preferred and the website as fallback.
- Reading tickets, wallpaper, cover collages and transparent-cover locks, PIN verification and reader resume.
- rc103 provides two shutdown choices: default light sleep followed by deep sleep after ten minutes, or complete power-off. The separate lock-power selector is removed. Overnight battery use and deep-wake behavior still require hardware validation.

## Install and update

Open the [CloudZao Burner Registry](https://burner.cloudzao.com/zh/registry) in desktop Chrome or Edge and select **Metalio E-Ink4 Plus**.

**First installation requires restoring the official Metalio firmware and entering BOOT from that firmware.** A compatible existing kiikoread base can update directly. The installer defaults to preserving settings, offers optional data clearing, retains TF files and creates no pre-flash backup.

Use the Release's `Metalio-S31-update.bin` for a TF update from device settings. An application Bin requires the compatible S31 dual-slot base; never write it directly to `0x0`. Use the website or matching USB package for a complete installation.

## Build

The shared `main/` reader/UI is selected with the hardware backend in `boards/metalio47/`. Use the matching ESP32-S31 SDK, toolchain and locked managed components. See [docs/BOARDS.md](docs/BOARDS.md) for complete commands and the documented waveform/fallback boundaries. The rc104 build configuration is shown in the [Chinese build guide](README.md#构建).

Keep the raw GC48/GL48/DU20 tables and board power sequencing. Validate chip, project, version, partitions and checksums before using an image.

## License and contributions

[LICENSE](LICENSE), [third-party notices](THIRD_PARTY_NOTICES.md) and per-file identifiers retain the same scope as the Pico project: existing Apache-2.0 and third-party rights remain; explicitly marked new original material follows the Personal Study License, with commercial use requiring the relevant rights holder's permission.

Use this repository's Issues and Pull Requests for S31 contributions. Include the firmware version, board revision and reproduction steps. Hardware and vendor references: [CloudZao/Metalio-E-INK4-Plus](https://github.com/CloudZao/Metalio-E-INK4-Plus).
