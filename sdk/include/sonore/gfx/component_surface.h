// SPDX-License-Identifier: Apache-2.0
// What a GPU surface over a component needs whatever draws into it: where the
// component is and how much of it shows, and its software painting as a
// picture that another thread can take. OpenGLContext and MetalContext are
// built on it; nothing here is meant for a plugin.
#pragma once

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <utility>

#include "bitmap.h"
#include "component.h"
#include "graphics.h"

namespace sonore {
namespace gfx {
namespace surfacedetail {

/** Where the surface goes, in the units the platform positions children in:
 *  device pixels on Windows and X11, points on macOS. */
struct SurfaceBounds {
  int x = 0, y = 0, w = 0, h = 0;
  bool visible = false;
  /** The visible part, in the surface's OWN coordinates, when an ancestor
   *  clips it -- a GL view scrolled half out of a viewport. Empty = whole. */
  PixelRect clip;
  bool clipped = false;

  bool operator==(const SurfaceBounds& o) const {
    return x == o.x && y == o.y && w == o.w && h == o.h && visible == o.visible &&
           clipped == o.clipped && clip.x == o.clip.x && clip.y == o.clip.y &&
           clip.w == o.clip.w && clip.h == o.clip.h;
  }
  bool operator!=(const SurfaceBounds& o) const { return !(*this == o); }
};

struct Placement {
  SurfaceBounds bounds;
  int deviceWidth = 0, deviceHeight = 0;
  float logicalWidth = 0.0f, logicalHeight = 0.0f;
};

inline int roundToInt(float v) { return (int) std::floor(v + 0.5f); }

/** `scale`: device pixels per logical unit. `inPoints`: the platform places
 *  children in logical units, as AppKit does. */
inline Placement placementOf(const Component& component, float scale, bool inPoints) {
  const Point origin = component.localToRoot({0.0f, 0.0f});
  const Rect r(origin.x, origin.y, component.bounds().w, component.bounds().h);
  // The visible part: the component's rectangle cut down by every ancestor,
  // since a component scrolled half out of a viewport is drawn clipped by
  // the software painter and the surface must agree.
  Rect visible = r;
  for (const Component* p = component.parent(); p != nullptr; p = p->parent()) {
    const Point o = p->localToRoot({0.0f, 0.0f});
    visible = visible.intersection(Rect(o.x, o.y, p->bounds().w, p->bounds().h));
  }

  Placement out;
  // Edges rounded, not origin-and-size: a component at 10.4 with width 20.4
  // ends at 30.8, and rounding the width separately would leave the surface
  // a pixel short of where the software painter stopped.
  out.deviceWidth = roundToInt(r.right() * scale) - roundToInt(r.x * scale);
  out.deviceHeight = roundToInt(r.bottom() * scale) - roundToInt(r.y * scale);
  out.logicalWidth = r.w;
  out.logicalHeight = r.h;

  const float perUnit = inPoints ? 1.0f : scale;
  SurfaceBounds& b = out.bounds;
  b.x = roundToInt(r.x * perUnit);
  b.y = roundToInt(r.y * perUnit);
  b.w = roundToInt(r.right() * perUnit) - b.x;
  b.h = roundToInt(r.bottom() * perUnit) - b.y;
  b.visible = component.isShowing() && !r.isEmpty() && !visible.isEmpty();
  if (b.visible && (visible.x != r.x || visible.y != r.y || visible.w != r.w || visible.h != r.h)) {
    b.clipped = true;
    const int left = roundToInt(visible.x * perUnit) - b.x, top = roundToInt(visible.y * perUnit) - b.y;
    b.clip = PixelRect(left, top, roundToInt(visible.right() * perUnit) - b.x - left,
                       roundToInt(visible.bottom() * perUnit) - b.y - top);
  }
  return out;
}

inline bool isFullyTransparent(const Bitmap& b) {
  const uint8_t* p = b.data();
  for (size_t i = 3, n = b.sizeInBytes(); i < n; i += 4)
    if (p[i] != 0) return false;
  return true;
}

/** The component's own painting, made on the message thread and taken by the
 *  thread that draws the surface. */
class PaintedComponent {
public:
  /** Message thread, as often as it likes: paints at most every 30 ms. True
   *  when the picture changed, so a frame is due. */
  bool paintIfDue(Component& component, int width, int height, float scale) {
    const auto now = std::chrono::steady_clock::now();
    if (now - lastPaint_ < std::chrono::milliseconds(30)) return false;
    lastPaint_ = now;
    if (width <= 0 || height <= 0) return false;
    if (staging_.width() != width || staging_.height() != height)
      staging_.resize(width, height);
    else
      std::memset(staging_.data(), 0, staging_.sizeInBytes());
    {
      Graphics g(staging_);
      g.addTransform(Transform::scaling(scale, scale));
      component.paintTree(g);
    }
    if (staging_.width() == painted_.width() && staging_.height() == painted_.height() &&
        std::memcmp(staging_.data(), painted_.data(), staging_.sizeInBytes()) == 0)
      return false;
    std::swap(staging_, painted_);
    std::lock_guard<std::mutex> lock(lock_);
    pending_ = painted_;
    pendingEmpty_ = isFullyTransparent(painted_);
    isPending_ = true;
    return true;
  }
  /** The next paintIfDue paints: the surface moved or changed size. */
  void paintSoon() { lastPaint_ = std::chrono::steady_clock::time_point(); }

  /** Drawing thread: the newest picture, when there is one not yet taken.
   *  `empty`: it has nothing in it to draw. */
  bool take(Bitmap& into, bool& empty) {
    std::lock_guard<std::mutex> lock(lock_);
    if (!isPending_) return false;
    std::swap(into, pending_);
    empty = pendingEmpty_;
    isPending_ = false;
    return true;
  }

  /** With nobody drawing. */
  void clear() {
    std::lock_guard<std::mutex> lock(lock_);
    pending_ = Bitmap();
    isPending_ = false;
    staging_ = Bitmap();
    painted_ = Bitmap();
    lastPaint_ = std::chrono::steady_clock::time_point();
  }

private:
  Bitmap staging_, painted_; // the message thread's
  std::chrono::steady_clock::time_point lastPaint_{};
  std::mutex lock_;
  Bitmap pending_;
  bool pendingEmpty_ = true, isPending_ = false;
};

} // namespace surfacedetail
} // namespace gfx
} // namespace sonore
