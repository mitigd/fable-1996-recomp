# Third-party notices

The Fable port's own files are MIT licensed ([LICENSE](LICENSE)). A release also
ships or downloads the components below. License texts are in `licenses/`;
release packaging adds the texts of the libraries it bundles (SDL3, SDL3_ttf,
FreeType, curl, libarchive, xz, zlib, OpenSSL). Downloaded components carry their own.

## Shipped with the launcher

| Component | License | Source |
| --- | --- | --- |
| Flatlift launcher | MIT | https://github.com/mitigd/flatlift |
| SDL3 | zlib | https://github.com/libsdl-org/SDL |
| SDL3_ttf (with FreeType, HarfBuzz) | zlib; FreeType License; MIT | https://github.com/libsdl-org/SDL_ttf |
| libcurl | curl (MIT-style) | https://curl.se |
| libarchive | BSD-2-Clause | https://libarchive.org |
| zlib | zlib | https://zlib.net |
| xz (liblzma, Linux only) | 0BSD | https://tukaani.org/xz |
| OpenSSL (Linux only) | Apache-2.0 | https://openssl.org |
| Noto Sans | SIL Open Font License 1.1 | https://notofonts.github.io |
| DejaVu Sans | Bitstream Vera / DejaVu License | https://dejavu-fonts.github.io |

## Downloaded by the launcher

Pinned and checked by SHA-256. Installed once in the shared Flatlift folder.

| Component | License | Source |
| --- | --- | --- |
| Flatlift runtime and CLI | MIT | https://github.com/mitigd/flatlift |
| Wine DLLs (`kernel32`, `kernelbase`, `advapi32`, `winmm`, …) | LGPL-2.1-or-later | https://gitlab.winehq.org/wine/wine, at the commit pinned in Flatlift's `third_party/wine`; build sources in Flatlift's `winedll/` |
| LLVM / Clang (Linux) | Apache-2.0 WITH LLVM-exception | https://github.com/llvm/llvm-project |
| LLVM-MinGW (Windows) | Apache-2.0 WITH LLVM-exception; mingw-w64 licenses | https://github.com/mstorsjo/llvm-mingw |
| Vulkan loader | Apache-2.0 | https://github.com/KhronosGroup/Vulkan-Loader |

The Wine DLLs are recompiled into your local build. The LGPL lets you replace
them: rebuild them from the Wine source above and rebuild the game.

## Not included

No part of Fable is distributed: no executable, data, audio, video, artwork or
disc image, and no code generated from them.
