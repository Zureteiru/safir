# Vendored: picojpeg v1.1 (public domain)

`picojpeg.c` / `picojpeg.h` copied from https://github.com/richgel999/picojpeg.
Public domain (Rich Geldreich). Baseline JPEG, decodes one MCU (<= 16x16 px) at a time
with ~2.4 KB of static state, so the overlay can decode only the dialogue region of a
720p screenshot without a full-frame buffer.


## Local change

`convertCb()` / `convertCr()` wrote `*pDst++ = addAndClamp(pDst[0], v)`, which reads
and increments `pDst` unsequenced (undefined behaviour; GCC `-Wsequence-point`). Those
four statements are rewritten as `pDst[0] = addAndClamp(pDst[0], v); pDst++;`, which is
what the original intended. `getExtendOffset()` returned `((-1) << n) + 1` (left shift of a negative value, undefined
behaviour flagged by UBSan); it now returns the identical value `1 - (1 << n)`.
Speed (2026-11-24), decoded pixels unchanged:
- `huffDecode()` looks codes of up to 8 bits up in a 256-entry table per Huffman table
  (`HuffTable.mLook`, built in `huffCreate()`), instead of reading them a bit at a time.
- `pjpeg_set_skip_pixels()`: while set, `pjpeg_decode_mcu()` reads an MCU's coefficients
  but skips dequantisation, IDCT and colour conversion. Switch screenshots have no restart
  markers, so MCUs above a wanted region must still be read; only their pixels are skipped.

Built with `-Wno-unused-but-set-variable -Wno-unused-function` (unused progressive
JPEG fields and an unused `findEOI`).
