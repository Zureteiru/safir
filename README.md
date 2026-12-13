<h1>
  <img src="assets/logo/safir-banner.png" alt="Safir. safir /saˈfir/, noun. 1. Turkish: sapphire, a hard, clear blue gemstone. 2. Arabic (سفير, safīr): ambassador, envoy, one who carries a message between two sides." width="100%">
</h1>

**A Japanese pop-up dictionary for visual novels on the Nintendo Switch.** Press **ZL+ZR** to read Japanese text on screen and look up words offline. Development builds use Jitendex definitions with JMdict fallback entries.

> [!WARNING]
> **v0.31, early and rough, and written primarily by AI** (Claude, through Claude Code), tested by a human on one console. It misreads or misses text in some games. Read [Known Issues](https://github.com/Zureteiru/safir/wiki/Known-Issues) before you install it.

## Quick start

You need **Atmosphère** with **nx-ovlloader** (Tesla menu) or **Ultrahand**, and the default **4 MB** overlay memory.

1. Download `safir-v0.31-sd.zip` from [Releases](../../releases) and unzip it to the root of your SD card.
2. Restart the console. Open **Safir** once from the overlay menu.
3. Go back to your game and press **ZL+ZR**.
4. Move between words with the **D-pad**, press **A** for the dictionary popup, and **B** to go back to the game.

## Reader controls in development builds

Press **X** in Safir to open Settings.

On first use, **A** downloads the latest signed Safir dictionary pack and **B** continues offline. Use **Settings → Dictionaries** to check again. Safir downloads a prebuilt pack from the Safir service, verifies its signature and file hashes, then asks you to press **A** to restart the overlay. Press **B** during transfer to cancel. Allow about 32 MiB per download slot. The two slots alternate so the active pack stays intact through interruptions. **Y** in Dictionaries switches back to the original files in `switch/safir` when present. These controls require a build with the dictionary updater.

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

Safir is **GPL v3** ([LICENSE](LICENSE)). The OCR runtime and models come from [vita-vn-ocr](https://github.com/bee-san/vita-vn-ocr) by bee-san. The models are **non-commercial use only**. The [dictionary pack](tools/dictionary-license.txt) adapts [Jitendex](https://jitendex.org/), [JMdict](https://www.edrdg.org/wiki/index.php/JMdict-EDICT_Dictionary_Project) and [Jiten](https://jiten.moe) frequency ranks under CC BY-SA 4.0. See the [pitch credits](tools/pitch-license.txt) and [Yomitan](https://github.com/yomidevs/yomitan) deinflection rules.

Inspired by [Rubi for Vita](https://github.com/bee-san/Rubi_for_vita), [meikipop](https://github.com/rtr46/meikipop) and [hoshidicts](https://github.com/Manhhao/hoshidicts). Not affiliated with Nintendo or any game publisher.
