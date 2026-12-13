# Safir fix server

A Cloudflare Worker with one KV namespace, at `http://safir-fixes.yarak.workers.dev`.

| Request | Answer |
|---|---|
| `GET /v1/dictionaries/{manifest.bin,dict.bin,pitch.bin,credits.txt}` | Signed dictionary pack mirrored from a fixed GitHub release |
| `GET /v1/fix/<title id>` | the title's signed fix file, or 404 |
| `POST /v1/report` | stores a debug report (text, at most 4 KB, 90 days, at most 300 a day: the free plan has 1000 KV writes a day) |

The Worker holds no key: fixes are signed on the owner's PC and Safir checks the signature
against the key compiled into it (`include/safir_fix_pubkey.h`). That is why plain HTTP is
fine (the console has no TLS). Reports keep no IP address.

## Owner tasks

1. Once: make the signing key. The private key goes to `%USERPROFILE%\.safir\fix_signing_key.pem`
   (back it up, never commit it); the public key goes into `include/safir_fix_pubkey.h`.
   ```
   node tools/fixes/safir_fixes.js keygen
   ```
   Then rebuild Safir (`build_switch.ps1`). A build with the all-zero header downloads no fixes.
   The report endpoint takes POSTs from anyone (no login: consoles have no account). The daily
   cap keeps abuse from using up the KV writes that publishing needs.
2. Make a fix: a folder `fixes/<title id>/` with `relocs.txt` (`<game ver> <script ver> <old emu> <new emu>`),
   `index.txt` (a script name, for games without a 0xDC00 script) and/or `*.js` scripts. Publish:
   ```
   node tools/fixes/safir_fixes.js publish <title id>
   ```
3. Read reports: `node tools/fixes/safir_fixes.js reports [title id]`.
4. Change the Worker: `npx wrangler deploy` in `server/`.

Wrangler for the tool: `$WRANGLER`, else `server/node_modules/.bin/wrangler`, else `npx wrangler`.

## On the console

Settings > "Download hook fixes" and "Send hook reports", both off by default
(`fix_download`, `fix_report` in `config.ini`). Downloads happen at game start; a fix is kept
in `sdmc:/config/safir/fixes/<title id>.fix` and checked again each time it is used. Scripts
are looked up in `hooks/local/`, then the fix, then `hooks/`. A report is sent when a game's
script loads no working hooks, or (after the game closes) when its hooks hit but give no
Japanese text.

## Publishing dictionary updates

1. Refresh the pinned Jitendex release, checksum and credits. Build with no personal pitch ZIPs. Keep the previous dictionary for comparison.
2. Run `python tools/check_dictionary_order.py previous.bin dist/dict.bin`, the fast gate and the pitch tests. Investigate changes in existing lookup candidates before publication.
3. Run `node tools/dictionary_release.js YYYYMMDDNN` with an increasing ten-digit version. The signing key stays on the maintainer's PC.
4. Publish the four files from `dist/dictionaries-YYYYMMDDNN` in a separate GitHub release tagged `dictionaries-YYYYMMDDNN` with `--latest=false`. Advance the tag in `server/src/index.js` and deploy the Worker. Clients fetch the current manifest on request. Upstream changes require a new pack.

## Publishing software updates

`GET /v1/app/manifest.bin` mirrors `safir-manifest.bin` from the latest GitHub release; `GET /v1/app/<version>/safir.ovl` mirrors `safir.ovl` from the `app-<version>` release. Settings → Safir software update installs a newer signed overlay, keeps the old one as `switch/safir/safir.ovl.bak` and restarts.

1. Raise `SAFIR_APP_VERSION` in `include/safir_version.h` (YYYYMMDDNN, always increasing). Run the fast gate and `build_switch.ps1`.
2. Run `node tools/app_release.js YYYYMMDDNN`. It checks that `dist/safir.ovl` carries that version.
3. Publish `dist/app-YYYYMMDDNN/safir.ovl` and `safir-manifest.bin` in a GitHub release tagged `app-YYYYMMDDNN`, marked latest. Dictionary releases stay `--latest=false`. No Worker change is needed.
