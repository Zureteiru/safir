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
3. Return to the game and press **ZL+ZR**. Use the **D-pad** to select a word and see its entry. **A** toggles the popup, **Y** rescans and **B** goes back.

## Offline reading

OCR, text hooks, dictionary lookups and pitch accent work offline on the Switch. The SD package includes all the data you need to read.

Safir connects to the download mirror when you confirm an app or dictionary update. It verifies the signature and file hashes before installing. If you use AnkiConnect, Safir uses your local network to find Anki, load deck and field options, or send a card on request. Previewing a card works offline.

## Reader controls

Press **X** in Safir to open Settings.

At the first-use prompt, **A** downloads the latest signed Safir dictionary pack and **B** continues offline. Use **Settings → Dictionaries** to check again. Safir downloads a prebuilt pack from the Safir service, verifies its signature and file hashes, then asks you to press **A** to restart the overlay. Press **B** during transfer to cancel. Allow about 32 MiB per download slot. The two slots alternate so the active pack stays intact through interruptions. **Y** in Dictionaries switches back to the original files in `switch/safir` when present. Use **Settings → Safir software update** to check for an overlay update. Updating the overlay alone does not install new hooks, models or dictionaries. Use the full ZIP when upgrading from v0.31.

- **Instant hook textbox** → **Safir** shows the latest text from an attached game hook in a separate panel. It skips screen capture when the text fits and reuses the selection on repeated opens. **Game** keeps the selection over the game’s glyphs. Press **Y** for a fresh OCR scan.
- **Find a text hook for this game** is for games and game versions that no script supports. Open Safir on a line of dialogue with at least 10 characters and press **A** on this setting. Safir searches the game's memory for the line it read (5 to 15 seconds; keep the line on the screen). Then show the next line and open Safir again, twice. Safir uses the place that followed every line at once, and saves it in `switch/safir/hooks/local/found.txt`. After the next start of the game Safir reads the first two lines with OCR and checks that the place still holds the text; from then on the hook is permanent. In some games the place moves at each start. Safir then notes that, and searches again by itself while you scan the first few lines after a start. The search only reads the game's memory. Press **A** on the setting again to remove a found hook. Some games build their text in a way that has no fixed place; the search then says so.
- **Last lines:** click the left stick (**L3**) to see the last lines that the game's hook sent. Choose a line with up and down, open it with **A** to look up its words or make a card, and go back with **B**. The list is empty in games without a hook.
- **Names:** with `names.bin` in `switch/safir`, Safir knows 613,000 names of people and places, and the characters of about 900 games by their names on [VNDB](https://vndb.org). A character shows the reading and the role, for example "Kirihara Touko (main character)". VNDB's spoilers are left out.
- **Automatic textbox** learns where the game shows its text. After three different lines at the same place, Safir scans only that box, which is faster. It looks at the whole screen again when the text goes beyond the box, or when you press **Y**. A box that you draw yourself always wins. **Reset** in a game's settings removes the box and keeps it off for that game.
- **Instant scan** reads new text in the background while Safir is hidden, so the words are there when you open it.
- **Scan buttons** opens a picker. Move with the D-pad, toggle buttons with **A**, save with **X**, or cancel with **B**. A single button opens the overlay and keeps its usual function inside it. The default is **ZL+ZR**.
- **Pitch accent** works with both OCR and text hooks. It draws a line above high kana and below low kana. A step down at the right edge marks a drop after the word. For example, できる goes low, high, low. Click the right stick (**R3**) to cycle through alternatives. Safir skips missing or oversized contours. The index combines [Kanjium](https://github.com/mifunetoshiro/kanjium) and [UniDic-CWJ](https://clrd.ninjal.ac.jp/unidic/en/back_number_en.html) by spelling and reading. It describes dictionary forms, not sentence intonation.
- **OCR model** → **Large** fits in the default 4 MB overlay memory: during a scan it uses the popup's memory. Normal scenes take about 0.05 seconds longer than with Normal, a screen full of text about 0.5 seconds. Restart Safir to apply it. Safir uses Normal or Small if the model or space is unavailable. The active model appears in Settings.

### Add pitch dictionaries to a personal build

Place Yomitan pitch ZIPs in `.cache/pitch/` before building. The packager merges numeric downsteps and H/L patterns from `term_meta_bank_*.json` in filename order, followed by bundled sources. The first build downloads UniDic (about 555 MB) to the PC. Only the compact index goes on the Switch. Use the original SD files in Settings to keep using personal data after downloading an official pack.

### Make an Anki card

Press **−** on a dictionary entry to preview the word, reading, meanings and sentence. **Y** includes or excludes the sentence, **R** the picture of the game. **B** cancels. **A** saves the card. Safir asks Anki to reject duplicates in that deck.

For first-time setup, press **X** in the preview. With Anki and AnkiConnect running on a reachable PC, choose **Anki PC**. Safir searches the network (about 20 seconds) and loads the deck and note type lists. Use left and right to choose each value.

- **[Lapis](https://github.com/donkuri/lapis):** Safir picks a note type named Lapis by itself and fills in its fields by name: expression, furigana, reading, meaning, sentence with the word in bold, pitch position, picture and the game's name.
- **Other note types:** map **Word field** and **Answer field** to two different fields. The answer combines the reading, meanings, sentence and the game's title ID.

Without a connection to Anki the card stays on the SD card. Safir sends it with the next card, or when you press **A** on **Cards on the SD card** in Settings.

## Documentation

All details are in the **[wiki](https://github.com/Zureteiru/safir/wiki)**:
[Installation](https://github.com/Zureteiru/safir/wiki/Installation) ·
[Controls](https://github.com/Zureteiru/safir/wiki/Controls) ·
[Settings](https://github.com/Zureteiru/safir/wiki/Settings) ·
[Known Issues](https://github.com/Zureteiru/safir/wiki/Known-Issues) ·
[How It Works](https://github.com/Zureteiru/safir/wiki/How-It-Works) ·
[Building from Source](https://github.com/Zureteiru/safir/wiki/Building-from-Source)

## Licence and credits

The bundled [hook scripts](assets/hooks/LICENSE-0xDC00.txt), and those made from [LunaTranslator](https://github.com/HIllya51/LunaTranslator)'s hook table (GPL v3), run locally with [MicroQuickJS](libs/mquickjs/LICENSE). The [video engine register names](switch/vic40_config.h) are NVIDIA's (MIT).

Safir is **GPL v3** ([LICENSE](LICENSE)). The OCR runtime and models come from [vita-vn-ocr](https://github.com/bee-san/vita-vn-ocr) by bee-san. The models are **non-commercial use only**. The [dictionary pack](tools/dictionary-license.txt) adapts [Jitendex](https://jitendex.org/), [JMdict](https://www.edrdg.org/wiki/index.php/JMdict-EDICT_Dictionary_Project) and [Jiten](https://jiten.moe) frequency ranks under CC BY-SA 4.0. The [names](tools/names-license.txt) come from JMnedict (CC BY-SA 4.0) and [VNDB](https://vndb.org) (ODbL 1.0). See the [pitch credits](tools/pitch-license.txt) and [Yomitan](https://github.com/yomidevs/yomitan) deinflection rules.

Inspired by [Rubi for Vita](https://github.com/bee-san/Rubi_for_vita), [meikipop](https://github.com/rtr46/meikipop) and [hoshidicts](https://github.com/Manhhao/hoshidicts). Not affiliated with Nintendo or any game publisher.
