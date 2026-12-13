<h1>
  <img src="assets/logo/safir-banner.png" alt="Safir. safir /saˈfir/, noun. 1. Turkish: sapphire, a hard, clear blue gemstone. 2. Arabic (سفير, safīr): ambassador, envoy, one who carries a message between two sides." width="100%">
</h1>

**Safir v0.4 is an offline Japanese dictionary overlay for Nintendo Switch.** Press **ZL+ZR** to read a line, pick a word, and see its reading and meaning without leaving the game.

[Download the SD package](https://github.com/Zureteiru/safir/releases/download/v0.4/safir-v0.4-sd.zip) · [Changelog](releases/v0.4.md) · [Download the four demo images](https://github.com/Zureteiru/safir/releases/download/v0.4/safir-v0.4-demos.zip)

## See it in action

| 1 · OCR lookup | 2 · Instant textbox and pitch accent |
| --- | --- |
| ![A blue box marks 灯台 in the sentence. The popup gives the reading とうだい and meaning lighthouse.](assets/screenshots/01-lookup.png) | ![A blue pitch line shows low と followed by high うだい in the reader panel.](assets/screenshots/02-pitch.png) |
| **3 · Preview an Anki card** | **4 · Choose scan buttons** |
| ![Card preview with word, reading, meaning and optional sentence.](assets/screenshots/03-anki.png) | ![Scan button picker with ZL and ZR selected.](assets/screenshots/04-buttons.png) |

These are rendered UI demos with original scenery and dialogue. The [unmarked OCR input](assets/screenshots/harbor.jpg) reads **灯台の光が、海をゆっくり横切った。** Both Small and Normal recognized the entire line in a host test. The blue outline uses Normal’s detected word position. Results vary with fonts, contrast and layout.

> [!NOTE]
> Safir is experimental and largely AI-written. Hardware testing is limited. Some games have no compatible hooks, and OCR can miss dim or stylized text. See [Known Issues](https://github.com/Zureteiru/safir/wiki/Known-Issues).

## Quick start

Use Atmosphère with an overlay loader such as nx-ovlloader and Tesla Menu or Ultrahand. The default 4 MB overlay heap is enough for the standard setup.

1. Extract **safir-v0.4-sd.zip** to the SD root. Merge the `switch` folder. The ZIP includes the models, hooks, dictionaries and pitch data. It leaves your configuration in place.
2. Restart the console and launch **Safir** once from the overlay menu. Choose **B** at the dictionary prompt to use the included files offline.
3. Return to the game and press **ZL+ZR**. Use the **D-pad** to select a word, **A** to open its entry, **Y** to rescan and **B** to go back.

## Privacy and connections

**No FTP, PC or internet connection is required for reading.** Safir runs OCR, text hooks and lookups on the Switch. It runs no listening server, accepts no command files and sends no telemetry or hook reports. Automatic hook downloads, diagnostic logs, code dumps and saved scan images are disabled in v0.4 even if old settings enabled them. Settings and per-game textbox calibration stay on the SD card. Upgrading leaves older files untouched.

- **Manual updates** contact a read-only Cloudflare mirror of GitHub release files only when you confirm a download. The requests contain no game ID, screenshots or reading text. The mirror uses plain HTTP. Safir checks signatures and file hashes before installation. Network providers can see normal connection metadata such as your IP address.
- **Optional AnkiConnect** contacts your LAN when you ask Safir to find Anki, load setup details or send a card. Previewing a card stays local. Adding it sends the fields described below to your configured PC. Use a trusted network.
- **Existing FTP users** can disable any separate FTP or remote-control sysmodule they installed for testing. Safir neither installs nor manages those services.

## Reader controls

Press **X** in Safir to open Settings.

At the first-use prompt, **A** downloads the latest signed Safir dictionary pack and **B** continues offline. Use **Settings → Dictionaries** to check again. Safir downloads a prebuilt pack from the Safir service, verifies its signature and file hashes, then asks you to press **A** to restart the overlay. Press **B** during transfer to cancel. Allow about 32 MiB per download slot. The two slots alternate so the active pack stays intact through interruptions. **Y** in Dictionaries switches back to the original files in `switch/safir` when present. Use **Settings → Safir software update** to check for an overlay update. Updating the overlay alone does not install new hooks, models or dictionaries. Use the full ZIP when upgrading from v0.31.

- **Instant hook textbox** → **Safir** shows the latest text from an attached game hook in a separate panel. It skips screen capture when the text fits and reuses the selection on repeated opens. **Game** keeps the selection over the game’s glyphs. Press **Y** for a fresh OCR scan.
- **Scan buttons** opens a picker. Move with the D-pad, toggle buttons with **A**, save with **X**, or cancel with **B**. A single button opens the overlay and keeps its usual function inside it. The default is **ZL+ZR**.
- **Pitch accent** draws a line above high kana and below low kana. A step down at the right edge marks a drop after the word. For example, できる goes low, high, low. Click the right stick (**R3**) to cycle through alternatives. Safir skips missing or oversized contours. The index combines [Kanjium](https://github.com/mifunetoshiro/kanjium) and [UniDic-CWJ](https://clrd.ninjal.ac.jp/unidic/en/back_number_en.html) by spelling and reading. It describes dictionary forms, not sentence intonation.
- **OCR model** → **Large** requires extra loader memory, a dedicated model block and Instant scan off. Restart Safir to apply it. Safir falls back to Auto if the model or space is unavailable. The active model appears in Settings.

### Add pitch dictionaries to a personal build

Place Yomitan pitch ZIPs in `.cache/pitch/` before building. The packager merges numeric downsteps and H/L patterns from `term_meta_bank_*.json` in filename order, followed by bundled sources. The first build downloads UniDic (about 555 MB) to the PC. Only the compact index goes on the Switch. Use the original SD files in Settings to keep using personal data after downloading an official pack.

### Make an Anki card

Press **−** on a dictionary entry to preview the word, reading, meanings and selected line. **Y** includes or excludes that line. **B** cancels. **A** sends the note to AnkiConnect. Safir asks Anki to reject duplicates in that deck.

For first-time setup, press **X** in the preview. With Anki and AnkiConnect running on a reachable PC, choose **Anki PC**, then load the deck and note type lists with **A**. Use left and right to choose each value. Map **Word field** and **Answer field** to two different fields. The answer combines the reading, meanings, optional line with the word in bold, and game title ID. Return to the entry and press **−** again to review the destination.

## Documentation

All details are in the **[wiki](https://github.com/Zureteiru/safir/wiki)**:
[Installation](https://github.com/Zureteiru/safir/wiki/Installation) ·
[Controls](https://github.com/Zureteiru/safir/wiki/Controls) ·
[Settings](https://github.com/Zureteiru/safir/wiki/Settings) ·
[Known Issues](https://github.com/Zureteiru/safir/wiki/Known-Issues) ·
[How It Works](https://github.com/Zureteiru/safir/wiki/How-It-Works) ·
[Building from Source](https://github.com/Zureteiru/safir/wiki/Building-from-Source)

## Licence and credits

The bundled [hook scripts](assets/hooks/LICENSE-0xDC00.txt) run locally with [MicroQuickJS](libs/mquickjs/LICENSE).

Safir is **GPL v3** ([LICENSE](LICENSE)). The OCR runtime and models come from [vita-vn-ocr](https://github.com/bee-san/vita-vn-ocr) by bee-san. The models are **non-commercial use only**. The [dictionary pack](tools/dictionary-license.txt) adapts [Jitendex](https://jitendex.org/), [JMdict](https://www.edrdg.org/wiki/index.php/JMdict-EDICT_Dictionary_Project) and [Jiten](https://jiten.moe) frequency ranks under CC BY-SA 4.0. See the [pitch credits](tools/pitch-license.txt) and [Yomitan](https://github.com/yomidevs/yomitan) deinflection rules.

Inspired by [Rubi for Vita](https://github.com/bee-san/Rubi_for_vita), [meikipop](https://github.com/rtr46/meikipop) and [hoshidicts](https://github.com/Manhhao/hoshidicts). Not affiliated with Nintendo or any game publisher.
