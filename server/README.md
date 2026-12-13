# Safir manual downloads

The public Worker only mirrors signed GitHub release assets on request. It has no storage binding or application logging. The old report and per-title fix routes return 404, including for older clients. Previously submitted reports retain their original 90-day expiry.

- `GET /v1/dictionaries/{manifest.bin,dict.bin,pitch.bin,credits.txt}` uses a pinned dictionary release.
- `GET /v1/app/manifest.bin` uses the latest release’s signed software manifest.
- `GET /v1/app/<version>/safir.ovl` uses the corresponding release tag. Build 2026121304 maps to v0.4.

The Switch verifies downloaded files locally. Keep the signing key off the Worker. Deploy from this directory with `npx wrangler deploy`. Check both manifests and confirm that POST requests return 404.

## Publishing dictionary updates

1. Refresh the pinned Jitendex release, checksum and credits. Build with no personal pitch ZIPs. Keep the previous dictionary for comparison.
2. Run `python tools/check_dictionary_order.py previous.bin dist/dict.bin`, the fast gate and the pitch tests. Investigate changes in existing lookup candidates before publication.
3. Run `node tools/dictionary_release.js YYYYMMDDNN` with an increasing ten-digit version. The signing key stays on the maintainer's PC.
4. Publish the four files from `dist/dictionaries-YYYYMMDDNN` in a separate GitHub release tagged `dictionaries-YYYYMMDDNN` with `--latest=false`. Advance the tag in `server/src/index.js` and deploy the Worker. Clients fetch the current manifest on request. Upstream changes require a new pack.

## Publishing software updates

1. Raise `SAFIR_APP_VERSION` in `include/safir_version.h` (YYYYMMDDNN, always increasing). Run the fast gate and `build_switch.ps1`.
2. Run `node tools/app_release.js YYYYMMDDNN`. It checks that `dist/safir.ovl` carries that version.
3. Publish `dist/app-YYYYMMDDNN/safir.ovl` and `safir-manifest.bin` in a GitHub release tagged `app-YYYYMMDDNN`, marked latest. Dictionary releases stay `--latest=false`. For a named release such as v0.4, map the build number to that tag in the Worker before publishing.
