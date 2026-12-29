# Third-party notices

The Sonore SDK is Apache-2.0 (see `LICENSE`). Its own code (everything under
`sdk/include/sonore`, `sdk/examples` and `sdk/tests`) is original work, but
for the text shaping below that follows HarfBuzz, and the Unicode and
Microsoft data below that its text headers and tests carry.

This file lists everything that is **not** ours: code vendored into the tree,
code fetched at build time, and the format obligations that no software
licence can grant you.

## Vendored in this repository

These are committed under `sdk/third_party/`, unmodified except where noted.
Each retains its own licence, which travels with any copy you distribute.

| Component | Path | Licence | Copyright |
| --- | --- | --- | --- |
| CLAP plugin headers (v1.2) | `sdk/third_party/clap/` | MIT | © 2021 Alexandre BIQUE |
| LV2 specification headers | `sdk/third_party/lv2/` | ISC | © 2006–2012 Steve Harris, David Robillard; © 2000–2002 Richard W.E. Furse, Paul Barton-Davis, Stefan Westerfeld |
| VST3 C API (`vst3_c_api.h`) | `sdk/third_party/vst3/` | BSD-3-Clause | © 2025 Steinberg Media Technologies GmbH |
| minimp3 | `sdk/third_party/minimp3.h` | CC0 (public domain dedication) | lieff |
| stb_vorbis (v1.22) | `sdk/third_party/stb_vorbis.c` | MIT **or** public domain (Unlicense), at your option | Sean Barrett |

Unicode Character Database data, © 1991–2022 Unicode, Inc., under the
[Unicode License v3](https://www.unicode.org/license.txt): the tables generated
into `sdk/include/sonore/gfx/bidi.h`, `gfx/text_shaper.h` and
`gfx/line_break.h` (bidi classes, paired brackets, mirroring, Arabic joining
types, scripts, combining classes, canonical decompositions and compositions,
line breaking classes -- see `scripts/unicode/`), and
`sdk/tests/data/bidi/BidiCharacterTest-15.0.0-sample.txt` and
`sdk/tests/data/linebreak/LineBreakTest-15.0.0-sample.txt`, samples of
Unicode's bidi and line breaking conformance files. The licence asks that its
notice travel with copies of the data or be in their documentation; it is in
full under "Licence texts" below.

HarfBuzz, © 2010–2023 Google, Inc., Behdad Esfahbod, Red Hat, Inc. and the
others its `COPYING` names, under the "Old MIT" licence: the shapers in
`sdk/include/sonore/gfx/text_shaper.h` for Thai and Lao, Hangul, the Indic
scripts, Khmer, Myanmar and the Universal Shaping Engine follow HarfBuzz's
closely, and the syllable grammars and the Indic and Universal categories
`scripts/unicode/gen_syllables.py`, `gen_indic.py` and `gen_use.py`
regenerate are HarfBuzz's. The licence asks that its copyright
notice and two paragraphs appear in all copies; they are at the head of
`text_shaper.h`, which carries them wherever the header goes.

Microsoft's `IndicShapingInvalidCluster.txt`,
`IndicSyllabicCategory-Additional.txt` and
`IndicPositionalCategory-Additional.txt`, © Microsoft Corporation, under the
MIT licence, in full under "Licence texts" below: the sequences of a vowel
letter and a sign that look like another letter, and the Universal Shaping
Engine's corrections to the UCD's categories, generated into
`text_shaper.h` as `kInvalidClusters` and `kUseRanges`.

The licence texts of the vendored code live beside it: `clap/LICENSE`, `lv2/COPYING`,
`vst3/LICENSE.txt`, and inline at the foot of `minimp3.h` / `stb_vorbis.c`.
An installed SDK (`cmake --install`) carries `minimp3.h` and `stb_vorbis.c`
in `include/sonore/third_party/`, licences inline as above.

The vendored `stb_vorbis.c` carries local changes, each marked `SONORE LOCAL
FIX` in the source. All but one are about damaged files, which read or wrote
memory that was not theirs, asked for more of it than there is, or never gave
it back: such a file is refused now, and what it had is freed. The other is a cast that overflowed for a codebook of dozens of
dimensions, and gave it the wrong table on x86. What any other good file decodes
to is untouched, and so is everything that is not marked, which is upstream
v1.22.

`minimp3` and `stb_vorbis` are compiled inside an **anonymous namespace**, so
each translation unit gets an internal-linkage copy: a header-only SDK that
emitted external symbols from vendored C would collide the moment a plugin was
built from two files. For that, both files carry a local change, marked
`SONORE LOCAL CHANGE`: their `extern "C"` blocks are skipped when
`SONORE_CODEC_CPP_LINKAGE` is defined, which `audiofile_codecs.h` does, because
C language linkage made MSVC give the functions external linkage even inside
the anonymous namespace. `minimp3` has two constants under the same mark, written as
its own `VSET` so that MSVC for ARM64 compiles them; they are the same numbers.

### Licence texts

For the Unicode data:

```text
UNICODE LICENSE V3

COPYRIGHT AND PERMISSION NOTICE

Copyright © 1991-2026 Unicode, Inc.

NOTICE TO USER: Carefully read the following legal agreement. BY
DOWNLOADING, INSTALLING, COPYING OR OTHERWISE USING DATA FILES, AND/OR
SOFTWARE, YOU UNEQUIVOCALLY ACCEPT, AND AGREE TO BE BOUND BY, ALL OF THE
TERMS AND CONDITIONS OF THIS AGREEMENT. IF YOU DO NOT AGREE, DO NOT
DOWNLOAD, INSTALL, COPY, DISTRIBUTE OR USE THE DATA FILES OR SOFTWARE.

Permission is hereby granted, free of charge, to any person obtaining a
copy of data files and any associated documentation (the "Data Files") or
software and any associated documentation (the "Software") to deal in the
Data Files or Software without restriction, including without limitation
the rights to use, copy, modify, merge, publish, distribute, and/or sell
copies of the Data Files or Software, and to permit persons to whom the
Data Files or Software are furnished to do so, provided that either (a)
this copyright and permission notice appear with all copies of the Data
Files or Software, or (b) this copyright and permission notice appear in
associated Documentation.

THE DATA FILES AND SOFTWARE ARE PROVIDED "AS IS", WITHOUT WARRANTY OF ANY
KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT OF
THIRD PARTY RIGHTS.

IN NO EVENT SHALL THE COPYRIGHT HOLDER OR HOLDERS INCLUDED IN THIS NOTICE
BE LIABLE FOR ANY CLAIM, OR ANY SPECIAL INDIRECT OR CONSEQUENTIAL DAMAGES,
OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS,
WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION,
ARISING OUT OF OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THE DATA
FILES OR SOFTWARE.

Except as contained in this notice, the name of a copyright holder shall
not be used in advertising or otherwise to promote the sale, use or other
dealings in these Data Files or Software without prior written
authorization of the copyright holder.
```

For Microsoft's lists:

```text
MIT License

Copyright (c) Microsoft Corporation.

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE
```

## Fetched at build time, never vendored

| Component | How | Licence |
| --- | --- | --- |
| Microsoft WebView2 SDK | CMake `FetchContent` (`sdk/cmake/FetchWebView2.cmake`), Windows GUI builds only | BSD-3-Clause, redistributable |

It is fetched rather than committed because the static loader is ~10 MB per
architecture. Linking is static, so a shipped `.clap` needs no DLL beside it.

## Deliberately absent: do not commit these

Three SDKs that belong to others and are not redistributable. Only the AAX
one is ever asked for: without it the build skips the AAX plugin, and says so.

- **Steinberg ASIO SDK**: not needed. The Windows standalone declares the
  driver interface itself (`sonore/audio_asio.h`), so no Steinberg code is
  compiled, linked or shipped. `sdk/third_party/asio/` is git-ignored so that
  a copy put there is never committed.
- **Avid AAX SDK**: Avid's, under the AAX SDK licence or the GPLv3, given to
  registered developers at developer.avid.com/aax. Never vendored here:
  `sonore_add_aax()` builds against the copy `SONORE_AAX_SDK_ROOT` names and
  skips, saying why, without one. `aax_wrapper.h` is our own code. A plugin
  built with it links Avid's AAX library, so its builder is bound by the
  licence they accepted when they downloaded the SDK.
- **Apple SDKs**: used only by the optional cross-compilation images. Never
  push an image containing them to a public registry.

## Format obligations a licence cannot grant you

Apache-2.0 governs *this code*. It cannot grant rights the format owners hold:

- **VST3**: the C API header is BSD-3-Clause. Since VST 3.8 (October 2025)
  Steinberg asks for no licence agreement to distribute a VST3, commercially
  or not; the VST name and logo are optional, and using them means following
  Steinberg's usage guidelines.
- **VST2**: impossible on purpose. Steinberg ended VST2 licensing in October
  2018 and no longer distributes the SDK; `sonore_add_vst2()` exists solely to
  fail with that explanation so nobody mistakes its absence for an oversight.
- **AAX**: a retail Pro Tools loads only a plugin Avid has approved and PACE
  has signed. Ask audiosdk@avid.com for the signing tools, and sign every
  build with `wraptool` before shipping it; a developer build of Pro Tools
  loads unsigned plugins for testing.
- **Audio Units**: building and distributing AUs is governed by Apple's
  developer terms for the platform you ship on.

CLAP and LV2 carry no such obligation: both are free formats, which is why the
SDK treats CLAP as its reference target.

## Trademarks

"Sonore", "Sonorie" and the Sonorie logo are not licensed by Apache-2.0
(section 6). You may state that your product is built with the Sonore SDK; you
may not name a fork or a derived product in a way that suggests it is the
official one.

VST is a trademark of Steinberg Media Technologies GmbH. Audio Units and macOS
are trademarks of Apple Inc. All other trademarks are the property of their
respective owners, and are used here only to identify the formats this SDK
can build.

Licensing or naming questions (including whether a particular use of the name
is fine) go to **legal@sonorie.com**. Bugs and features belong in the issue
tracker, and vulnerabilities in `SECURITY.md`.
