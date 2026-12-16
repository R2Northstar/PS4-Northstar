# Third-party code in the token helper

## LegionPlus RTech decompression

`src-tauri/native/rtech_decompress.cpp` and `rtech_decompress.h` hold the
RTech pak decompressor from [LegionPlus](https://github.com/r-ex/LegionPlus)
(`Legion/src/rtech.cpp` and `Legion/rtech.h`, commit
`a0344e34cb16d82bd1d79e0d6cc0ef999f614d2a`), by Kawe Mazidjatari and the
LegionPlus contributors.

It is licensed under the GNU General Public License, version 3. The licence
text is in `src-tauri/native/LICENSE-GPL-3.0.txt`.

Changes from the original:

- only the decompression code and its lookup tables are kept;
- integer literal suffixes are standard C++ (`LL`, `ULL`), and the signed
  lookup table is stored as bytes and read back as signed, so GCC and Clang
  build it;
- `RtechDecompressPak` wraps it: it checks the header sizes, decompresses a
  whole pak and marks the result as uncompressed.

The helper uses it to read the PS4 game's own paks, which are compressed, when
it gives a map mod's shaders the PS4's compiled ones. Because this code is
GPL-3, a token helper binary built with it is distributed under the GPL-3.
