#pragma once

// PS Vita, 0.46.0 test 141: which of a copy texture's surfaces an EFB copy is drawn into (vita_gl.cpp,
// Texture::place). Apart from the rest and with no GL in it, so that the PC plays a session's copies
// through the same code (~/tools/copysizes).
//
// A copy texture keeps a surface (a texture and the framebuffer drawing into it) for each size it is
// copied at. A new one takes the render worker some 20 ms (vitaGL makes the framebuffer's render target
// and depth buffer at its first scene) and one of the 48 render targets GXM gives a process. A size that
// changes as it goes made one nearly every frame: the scan window's, whose copy follows the visor's
// magnification while it opens, and the window as it grows to scan; and the space warp's square, 217 or
// 218 of the screen's pixels a side by where it is. A player's 65 minutes with release 1.1 made 2,399, and
// the scan window, opening, asked for the one GXM had no render target left for.
//
// So a size has a surface of its own made once kSettledAsks presents have asked for it, each within
// kRecentPresents of the one before. Till then the copy is stretched over the whole of another of the
// texture's surfaces, the smallest that holds it: a draw's coordinates sample a copy whole, whatever its
// size (a scaled frame's copies already relied on that). Where none holds it, one the frame's size is
// made, which holds them all. A surface used in the last kRecentPresents is never let go for another size,
// so sizes past the slots cannot take turns at making each other's.

#include <cstdint>

namespace aurora::vita_gl::copy_sizes {

constexpr int kSurfaces = 8;    // sizes a copy texture keeps a surface for
constexpr int kAskedSizes = 16; // sizes it remembers being asked for
constexpr uint32_t kSettledAsks = 6;
constexpr uint32_t kRecentPresents = 120;

struct Size {
  uint16_t width = 0; // 0: no surface here
  uint16_t height = 0;
  uint32_t used = 0; // the present of its last copy

  bool made() const noexcept { return width != 0; }
  bool is(int w, int h) const noexcept { return width == w && height == h; }
  bool holds(int w, int h) const noexcept { return width >= w && height >= h; }
  uint32_t area() const noexcept { return uint32_t{width} * height; }
};

// The sizes a texture's copies asked for lately, and in how many presents each.
class Asked {
public:
  // A copy at `width` x `height` in this present: the presents that have asked for that size so far, this
  // one counted, none more than kRecentPresents after the one before.
  uint32_t note(int width, int height, uint32_t present) noexcept {
    Entry* place = &m_entries[0];
    for (Entry& entry : m_entries) {
      if (entry.presents != 0 && entry.width == width && entry.height == height) {
        const uint32_t since = present - entry.last;
        if (since > kRecentPresents) {
          entry.presents = 1;
        } else if (since != 0) {
          ++entry.presents;
        }
        entry.last = present;
        return entry.presents;
      }
      // Else it takes an empty entry, or the one asked for the longest ago.
      if (place->presents != 0 && (entry.presents == 0 || present - entry.last > present - place->last)) {
        place = &entry;
      }
    }
    *place = {static_cast<uint16_t>(width), static_cast<uint16_t>(height), present, 1};
    return 1;
  }

private:
  struct Entry {
    uint16_t width = 0;
    uint16_t height = 0;
    uint32_t last = 0;
    uint32_t presents = 0; // 0: empty
  };
  Entry m_entries[kAskedSizes];
};

enum class Place : uint8_t {
  Own,     // its surface of that size
  Make,    // a surface made (or a kept one taken) in `slot`, of the choice's size
  Stretch, // `slot`'s, of another size
  None,    // nowhere: no surface of its own, and no room for one
};

// `width` x `height` is the chosen surface's own size, which the copy fills whole.
struct Choice {
  Place place = Place::None;
  int slot = 0;
  int width = 0;
  int height = 0;
};

// What can be had for a size it has no surface for: a kept one as it is, at no cost, or one made
// (GXM has a render target left).
struct Supply {
  bool keptOwn = false;   // a kept surface of the copy's size
  bool keptFrame = false; // a kept surface of the frame's size
  bool room = false;
};

// The surface for a copy at `width` x `height` in a frame of `frameWidth` x `frameHeight`. `asks` is
// Asked::note's count for it; `settled` when its size is known to stay (a palette conversion's).
inline Choice choose(const Size (&own)[kSurfaces], int width, int height, int frameWidth, int frameHeight,
                     uint32_t asks, bool settled, uint32_t present, const Supply& supply) noexcept {
  int holder = -1;  // the smallest that holds it
  int largest = -1;
  int empty = -1;
  int oldest = -1;
  for (int i = 0; i < kSurfaces; ++i) {
    const Size& size = own[i];
    if (!size.made()) {
      empty = empty < 0 ? i : empty;
      continue;
    }
    if (size.is(width, height)) {
      return {Place::Own, i, width, height};
    }
    if (size.holds(width, height) && (holder < 0 || size.area() < own[holder].area())) {
      holder = i;
    }
    if (largest < 0 || size.area() > own[largest].area()) {
      largest = i;
    }
    if (oldest < 0 || present - size.used > present - own[oldest].used) {
      oldest = i;
    }
  }
  const auto stretch = [&own](int slot) { return Choice{Place::Stretch, slot, own[slot].width, own[slot].height}; };
  // Where another would go: an empty slot, or the place of one no copy has used lately.
  const int slot = empty >= 0 ? empty : present - own[oldest].used > kRecentPresents ? oldest : -1;
  if (slot >= 0) {
    // Its first copy; a size that stayed; or a kept surface, exact and free.
    if (supply.keptOwn || (supply.room && (largest < 0 || settled || asks >= kSettledAsks))) {
      return {Place::Make, slot, width, height};
    }
  }
  if (holder >= 0) {
    return stretch(holder);
  }
  if (slot >= 0 && (supply.room || supply.keptFrame)) {
    return {Place::Make, slot, width > frameWidth ? width : frameWidth, height > frameHeight ? height : frameHeight};
  }
  if (largest >= 0) {
    return stretch(largest);
  }
  return {};
}

// The surfaces textures let go of (vita_gl.cpp, g_keptSurfaces): whether one stays, asked of each after a
// present, the latest let go first (`pooled` counts through them, from 0). Every one stays kKeptPresents,
// while the GPU may have scenes with it. Past that the last kPooled small ones do, for the next texture
// copied at their size, unless over kPoolTargets render targets are held (`held`, these among them).
constexpr uint32_t kKeptPresents = 8;
constexpr int kPooled = 8;
constexpr uint32_t kPooledPixels = 320 * 320;
constexpr int kPoolTargets = 30;

inline bool stays(uint32_t presents, uint32_t pixels, int held, int& pooled) noexcept {
  if (presents < kKeptPresents) {
    return true;
  }
  if (pixels > kPooledPixels || held > kPoolTargets || pooled >= kPooled) {
    return false;
  }
  ++pooled;
  return true;
}

} // namespace aurora::vita_gl::copy_sizes
