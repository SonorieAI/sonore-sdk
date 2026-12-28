// SPDX-License-Identifier: Apache-2.0
//
// PNG, into the same premultiplied RGBA a Bitmap holds.
//
// ── Why a plugin needs it ───────────────────────────────────────────────────
//
// A logo. A texture behind a panel. A knob drawn by a designer rather than by
// arithmetic. All of it was free in a webview -- an <img> tag -- and impossible
// in the native UI, which could draw shapes and text and nothing that came out
// of an image editor.
//
// ── PNG only, and 8 bits only ───────────────────────────────────────────────
//
// Not JPEG: a plugin's artwork is flat colour and hard edges, which is what PNG
// is for and what JPEG is worst at, and a JPEG decoder is a DCT and a Huffman
// decoder and a colour transform for a format nobody should be using here.
//
// 16-bit-per-channel PNGs are read and reduced to 8, because a Bitmap is 8 and
// keeping the extra bits would mean carrying them nowhere. Interlaced ones are
// read like any other: an image editor writes them if a box was left ticked, and
// nobody can tell by looking.
//
// ── Every length in the file is attacker-controlled ─────────────────────────
//
// A PNG arrives from wherever a plugin's assets came from, which for a
// generated plugin is a pipeline nobody audits. Width times height times four
// overflows a 32-bit size at a width and height that both fit in the header, so
// the size is computed in 64 bits and refused before anything is allocated.
#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "bitmap.h"
#include "inflate.h"

namespace sonore {
namespace gfx {

/**
 * A decoded image, or a reason it is not one.
 *
 * The reason is a string rather than an enum because it goes in front of a
 * person: "PNG has no image data" tells somebody what to do, where
 * kErrorUnsupported tells them to go and read a header.
 */
struct PngImage {
  /** The picture, premultiplied RGBA at 8 bits a channel: 16-bit files
   *  reduced, grey and palette images expanded, tRNS transparency applied.
   *  Empty for every failure; see `error`. */
  Bitmap bitmap;
  /** Why there is no picture, as a sentence in English; empty on success. */
  std::string error;
  /** True on success: `error` is empty. */
  bool ok() const { return error.empty(); }
};

/**
 * Decodes a PNG from bytes in memory into a premultiplied RGBA Bitmap. What it
 * reads and refuses, and why every length is distrusted, is in the file
 * comment.
 *
 * Stateless: decode() is a static function of its input, safe from any thread
 * but not the audio thread (it inflates and allocates). Any failure, including
 * a header that asks for more than kMaxPixels, comes back as an empty bitmap
 * and a sentence in `error`. ImageFileFormat is the entry point that also
 * reads JPEG and GIF.
 */
class PngDecoder {
public:
  /** No image a plugin embeds is anywhere near this, and it stops a header
   *  claiming 60000x60000 from asking for fourteen gigabytes before anything
   *  has looked at whether the file even contains that much. */
  static constexpr uint64_t kMaxPixels = 64ull * 1024ull * 1024ull;

  /** Decodes `size` bytes at `data`, only read during the call. Null data
   *  is "not a PNG file", whatever the size. */
  static PngImage decode(const uint8_t* data, size_t size) {
    PngImage result;

    static const uint8_t kSignature[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    // Null is checked, not only the size: null with a size of 8 or more was
    // read through by the memcmp.
    if (!data || size < 8 || std::memcmp(data, kSignature, 8) != 0) {
      result.error = "not a PNG file";
      return result;
    }

    uint32_t width = 0, height = 0;
    int depth = 0, colourType = 0, interlace = 0;
    bool haveHeader = false;
    std::vector<uint8_t> compressed;
    std::vector<uint8_t> palette;      // RGB triples
    // The tRNS chunk: one alpha per palette entry -- or, for a grey or RGB
    // image, the colour that is transparent (see ColourKey below).
    std::vector<uint8_t> paletteAlpha;

    size_t at = 8;
    while (at + 8 <= size) {
      const uint32_t length = readBE32(data + at);
      const char* type = (const char*) (data + at + 4);
      // In 64 bits, because at + 12 + length in 32 would wrap and let a chunk
      // claim a length that reaches past the file while appearing not to.
      if ((uint64_t) at + 12ull + (uint64_t) length > (uint64_t) size) {
        result.error = "truncated PNG: a chunk claims more data than the file holds";
        return result;
      }
      const uint8_t* body = data + at + 8;

      if (std::memcmp(type, "IHDR", 4) == 0) {
        if (length < 13) {
          result.error = "malformed PNG header";
          return result;
        }
        width = readBE32(body);
        height = readBE32(body + 4);
        depth = body[8];
        colourType = body[9];
        interlace = body[12];
        haveHeader = true;

        if (width == 0 || height == 0) {
          result.error = "PNG has no pixels";
          return result;
        }
        if ((uint64_t) width * (uint64_t) height > kMaxPixels) {
          result.error = "PNG is larger than this decoder will allocate";
          return result;
        }
        if (interlace > 1) {
          result.error = "unknown PNG interlace method";
          return result;
        }
        if (depth != 1 && depth != 2 && depth != 4 && depth != 8 && depth != 16) {
          result.error = "unsupported PNG bit depth";
          return result;
        }
        if (colourType != 0 && colourType != 2 && colourType != 3 && colourType != 4 &&
            colourType != 6) {
          result.error = "unsupported PNG colour type";
          return result;
        }
        // And the PAIR, which the two checks above do not test. The spec
        // allows grey at every depth, a palette at 1-8 bits, and RGB, grey +
        // alpha and RGBA at 8 or 16 only. A 16-bit PALETTE image passed both
        // checks, came out as one channel of two bytes, and the 16-bit
        // expansion fell through to its RGBA case and read p[6] -- past the
        // end of the image data, into the heap, and out into the picture.
        const bool paired = colourType == 0 || (colourType == 3 ? depth <= 8 : depth >= 8);
        if (!paired) {
          result.error = "PNG bit depth is not one its colour type allows";
          return result;
        }
      } else if (std::memcmp(type, "PLTE", 4) == 0) {
        palette.assign(body, body + length);
      } else if (std::memcmp(type, "tRNS", 4) == 0) {
        paletteAlpha.assign(body, body + length);
      } else if (std::memcmp(type, "IDAT", 4) == 0) {
        // Appended, because a PNG may split its data across any number of IDAT
        // chunks and several encoders do -- a decoder that took only the first
        // works on its own test images and on nobody else's.
        compressed.insert(compressed.end(), body, body + length);
      } else if (std::memcmp(type, "IEND", 4) == 0) {
        break;
      }

      at += 12ull + (uint64_t) length; // 4 length + 4 type + body + 4 CRC
    }

    if (!haveHeader) {
      result.error = "PNG has no header chunk";
      return result;
    }
    if (compressed.empty()) {
      result.error = "PNG has no image data";
      return result;
    }

    const int channels = channelsFor(colourType);
    const uint64_t bitsPerPixel = (uint64_t) channels * (uint64_t) depth;
    // An interlaced image is seven smaller ones after each other (Adam7), each
    // with every so manyth pixel, and any other is one with all of them.
    static const Pass kAll[] = {{0, 0, 1, 1}};
    static const Pass kAdam7[] = {{0, 0, 8, 8}, {4, 0, 8, 8}, {0, 4, 4, 8}, {2, 0, 4, 4},
                                  {0, 2, 2, 4}, {1, 0, 2, 2}, {0, 1, 1, 2}};
    const Pass* const passes = interlace ? kAdam7 : kAll;
    const int numPasses = interlace ? 7 : 1;
    const auto rowOf = [&](uint32_t across) { return ((uint64_t) across * bitsPerPixel + 7ull) / 8ull; };
    uint64_t expected = 0;
    for (int i = 0; i < numPasses; ++i) {
      const uint32_t across = passes[i].width(width);
      // One filter byte per row, which is the +1. A pass with no pixels has no rows.
      if (across > 0) expected += (rowOf(across) + 1ull) * (uint64_t) passes[i].height(height);
    }

    std::vector<uint8_t> raw;
    // Some encoders compress more than the rows the header describes; what is
    // past them is not part of the picture.
    if (!Inflater::inflateZlibPrefix(compressed.data(), compressed.size(), raw, (size_t) expected)) {
      result.error = "PNG image data could not be decompressed";
      return result;
    }
    if (raw.size() < expected) {
      result.error = "PNG image data is shorter than its header describes";
      return result;
    }

    // For grey and RGB images tRNS is not a table but ONE colour, the one that
    // is transparent: two bytes of grey or six of RGB, at the image's own
    // depth. Optimisers write it -- oxipng and OptiPNG turn an RGBA icon
    // whose only transparency is a fully clear background into RGB plus this
    // key, a quarter smaller -- and read as a palette's alphas it was never
    // looked at, so that background came out opaque, in whatever colour the
    // encoder chose for it. Compared against the samples at full depth, as
    // libpng and the browsers compare them: at 16 bits a colour one step off
    // the key in its low byte is a different colour, not a transparent one.
    ColourKey key;
    if (colourType == 0 && paletteAlpha.size() >= 2) {
      key.present = true;
      key.r = key.g = key.b = readBE16(paletteAlpha.data());
    } else if (colourType == 2 && paletteAlpha.size() >= 6) {
      key.present = true;
      key.r = readBE16(paletteAlpha.data());
      key.g = readBE16(paletteAlpha.data() + 2);
      key.b = readBE16(paletteAlpha.data() + 4);
    }

    result.bitmap.resize((int) width, (int) height);
    uint8_t* rows = raw.data();
    for (int i = 0; i < numPasses && result.error.empty(); ++i) {
      const uint32_t across = passes[i].width(width), down = passes[i].height(height);
      if (across == 0 || down == 0) continue;
      const size_t bytesPerRow = (size_t) rowOf(across);
      if (!unfilter(rows, down, bytesPerRow, (int) ((bitsPerPixel + 7) / 8)))
        result.error = "PNG uses an unknown row filter";
      else if (!expand(rows, across, down, bytesPerRow, depth, colourType, palette, paletteAlpha,
                       key, passes[i], result.bitmap))
        result.error = "PNG palette index is out of range";
      rows += (bytesPerRow + 1) * (size_t) down;
    }
    // Sized and part-expanded by now; a failure's bitmap is empty, like every
    // other.
    if (!result.error.empty()) result.bitmap = Bitmap();
    return result;
  }

  /** Decodes the whole of `bytes` -- a file read into memory. */
  static PngImage decode(const std::vector<uint8_t>& bytes) {
    return decode(bytes.data(), bytes.size());
  }

private:
  /** The one transparent colour of a grey or RGB image, as its samples. */
  struct ColourKey {
    bool present = false;
    uint32_t r = 0, g = 0, b = 0;
  };

  /** Which pixels a pass has: from here, and every so many. */
  struct Pass {
    uint32_t x, y, dx, dy;
    uint32_t width(uint32_t of) const { return of > x ? (of - x + dx - 1) / dx : 0; }
    uint32_t height(uint32_t of) const { return of > y ? (of - y + dy - 1) / dy : 0; }
  };

  static uint32_t readBE32(const uint8_t* p) {
    return ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16) | ((uint32_t) p[2] << 8) |
           (uint32_t) p[3];
  }

  static uint32_t readBE16(const uint8_t* p) { return ((uint32_t) p[0] << 8) | (uint32_t) p[1]; }

  static int channelsFor(int colourType) {
    switch (colourType) {
      case 0: return 1; // grey
      case 2: return 3; // RGB
      case 3: return 1; // palette index
      case 4: return 2; // grey + alpha
      default: return 4; // RGBA
    }
  }

  /**
   * Undo the per-row filters, in place.
   *
   * Each row is predicted from the one above and the pixel to the left, and the
   * file stores the difference. It has to be undone top to bottom because every
   * row depends on the reconstructed row above -- not on the stored one.
   */
  static bool unfilter(uint8_t* raw, uint32_t height, size_t bytesPerRow, int bytesPerPixel) {
    if (bytesPerPixel < 1) bytesPerPixel = 1;
    for (uint32_t y = 0; y < height; ++y) {
      const size_t rowStart = (size_t) y * (bytesPerRow + 1);
      const uint8_t filter = raw[rowStart];
      uint8_t* row = raw + rowStart + 1;
      const uint8_t* above = y > 0 ? raw + (size_t) (y - 1) * (bytesPerRow + 1) + 1 : nullptr;

      for (size_t i = 0; i < bytesPerRow; ++i) {
        const int a = i >= (size_t) bytesPerPixel ? row[i - (size_t) bytesPerPixel] : 0;
        const int b = above ? above[i] : 0;
        const int c = (above && i >= (size_t) bytesPerPixel)
                          ? above[i - (size_t) bytesPerPixel]
                          : 0;
        switch (filter) {
          case 0: break;
          case 1: row[i] = (uint8_t) (row[i] + a); break;
          case 2: row[i] = (uint8_t) (row[i] + b); break;
          case 3: row[i] = (uint8_t) (row[i] + (a + b) / 2); break;
          case 4: row[i] = (uint8_t) (row[i] + paeth(a, b, c)); break;
          default: return false;
        }
      }
    }
    return true;
  }

  /** The Paeth predictor: whichever of left, above and above-left is closest to
   *  their linear estimate. Ties go to `a`, then `b` -- the order matters and
   *  getting it wrong produces an image that is right except along edges. */
  static int paeth(int a, int b, int c) {
    const int p = a + b - c;
    const int pa = p > a ? p - a : a - p;
    const int pb = p > b ? p - b : b - p;
    const int pc = p > c ? p - c : c - p;
    if (pa <= pb && pa <= pc) return a;
    if (pb <= pc) return b;
    return c;
  }

  /** Rows of whatever the file holds, into premultiplied RGBA. */
  static bool expand(const uint8_t* raw, uint32_t width, uint32_t height,
                     size_t bytesPerRow, int depth, int colourType,
                     const std::vector<uint8_t>& palette,
                     const std::vector<uint8_t>& paletteAlpha, const ColourKey& key,
                     const Pass& pass, Bitmap& out) {
    const int channels = channelsFor(colourType);

    for (uint32_t y = 0; y < height; ++y) {
      const uint8_t* row = raw + (size_t) y * (bytesPerRow + 1) + 1;
      for (uint32_t x = 0; x < width; ++x) {
        uint8_t r = 0, g = 0, b = 0, a = 255;

        if (depth == 16) {
          // The low byte is dropped rather than rounded. A Bitmap is 8 bits, so
          // the extra precision has nowhere to go; rounding would cost a
          // multiply per channel for a difference of at most one level.
          const uint8_t* p = row + ((size_t) x * (size_t) channels) * 2;
          if (colourType == 0) {
            r = g = b = p[0];
            if (key.present && readBE16(p) == key.r) a = 0;
          } else if (colourType == 2) {
            r = p[0];
            g = p[2];
            b = p[4];
            if (key.present && readBE16(p) == key.r && readBE16(p + 2) == key.g && readBE16(p + 4) == key.b)
              a = 0;
          } else if (colourType == 4) {
            r = g = b = p[0];
            a = p[2];
          } else {
            r = p[0];
            g = p[2];
            b = p[4];
            a = p[6];
          }
        } else if (depth == 8) {
          const uint8_t* p = row + (size_t) x * (size_t) channels;
          if (colourType == 0) {
            r = g = b = p[0];
            if (key.present && p[0] == key.r) a = 0;
          } else if (colourType == 2) {
            r = p[0];
            g = p[1];
            b = p[2];
            if (key.present && p[0] == key.r && p[1] == key.g && p[2] == key.b) a = 0;
          } else if (colourType == 3) {
            const size_t index = (size_t) p[0];
            if (index * 3 + 2 >= palette.size()) return false;
            r = palette[index * 3];
            g = palette[index * 3 + 1];
            b = palette[index * 3 + 2];
            if (index < paletteAlpha.size()) a = paletteAlpha[index];
          } else if (colourType == 4) {
            r = g = b = p[0];
            a = p[1];
          } else {
            r = p[0];
            g = p[1];
            b = p[2];
            a = p[3];
          }
        } else {
          // 1, 2 and 4 bits: several pixels to a byte, most significant first.
          // Small logos and icons are palette-indexed at these depths all the
          // time, so this is not an exotic path.
          const uint32_t perByte = (uint32_t) (8 / depth);
          const uint8_t byte = row[x / perByte];
          const uint32_t shift = (uint32_t) (8 - depth) - (x % perByte) * (uint32_t) depth;
          const uint32_t value = (byte >> shift) & (uint32_t) ((1 << depth) - 1);
          if (colourType == 3) {
            const size_t index = (size_t) value;
            if (index * 3 + 2 >= palette.size()) return false;
            r = palette[index * 3];
            g = palette[index * 3 + 1];
            b = palette[index * 3 + 2];
            if (index < paletteAlpha.size()) a = paletteAlpha[index];
          } else {
            // Grey at 1, 2 or 4 bits is scaled to the full range, so a 1-bit
            // image is black and white rather than black and almost-black.
            const uint32_t maximum = (uint32_t) ((1 << depth) - 1);
            r = g = b = (uint8_t) (value * 255u / maximum);
            if (key.present && value == key.r) a = 0;
          }
        }

        // Premultiplied on the way in, because that is what a Bitmap holds and
        // what the rasteriser composites. A decoder that stored straight alpha
        // would draw a semi-transparent logo too bright.
        out.setPixel((int) (pass.x + x * pass.dx), (int) (pass.y + y * pass.dy),
                     PremulColour::from(Colour(r, g, b, a)));
      }
    }
    return true;
  }
};

} // namespace gfx
} // namespace sonore
