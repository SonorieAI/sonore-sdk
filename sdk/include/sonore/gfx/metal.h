// SPDX-License-Identifier: Apache-2.0
// Metal in a native editor on macOS: a surface over a component that a
// renderer of yours draws into, with the component's own painting on top.
//
//   struct Spectrum : MetalRenderer {
//     void metalContextCreated(MetalContext& c) override { ...pipelines... }
//     void renderMetal(const MetalFrame& f) override { ...encode draws... }
//     void metalContextClosing() override { ...release them... }
//   };
//   metal.setRenderer(&spectrum);
//   if (!metal.attachTo(view, editor.handle()))
//     log(metal.lastError());   // the component shows its own painting
//
// Metal objects cross this header as void*, so it needs no .mm file. In one,
// write (__bridge id<MTLRenderCommandEncoder>) frame.encoder; with metal-cpp,
// (MTL::RenderCommandEncoder*) frame.encoder.
//
// macOS only. Anywhere else attachTo returns false and says so, and the same
// source compiles; for one renderer on every platform there is OpenGLContext.
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "../apple_platform.h"
#include "bitmap.h"
#include "component.h"
#include "component_surface.h"

#if defined(__APPLE__) && !defined(SONORE_IOS)
#define SONORE_METAL 1
#include "window_cocoa.h"
#endif

namespace sonore {
namespace gfx {

class MetalContext;

/** One frame, as the renderer gets it. The pointers are the context's or
 *  Metal's own: use them during the call, retain what must outlive it. */
struct MetalFrame {
  void* device = nullptr;        ///< id<MTLDevice>
  void* commandQueue = nullptr;  ///< id<MTLCommandQueue>
  void* commandBuffer = nullptr; ///< id<MTLCommandBuffer>: committed for you after finishMetal
  /** id<MTLRenderCommandEncoder>, in renderMetal only: open, cleared, the
   *  viewport set to the whole surface. Do not end it. */
  void* encoder = nullptr;
  void* texture = nullptr; ///< id<MTLTexture>: the picture that will be shown
  int width = 0, height = 0; ///< device pixels
  float scale = 1.0f;        ///< device pixels per logical unit
  uint64_t index = 0;        ///< 0, 1, 2... since attachTo
  /** index % MetalContext::kFramesInFlight. The GPU has finished with the last
   *  frame that had this slot: keep one buffer per slot and write it freely. */
  int slot = 0;
};

/**
 * What a context calls to draw. All of it on the context's own render thread:
 * created once before the first frame, closing once after the last, with the
 * GPU finished.
 */
class MetalRenderer {
public:
  virtual ~MetalRenderer() {}
  /** Make pipelines, buffers and textures. */
  virtual void metalContextCreated(MetalContext&) {}
  /** Before the surface's own pass: compute, or drawing into textures of your
   *  own, with encoders you make from the command buffer and end. */
  virtual void prepareMetal(const MetalFrame&) {}
  /** Encode the picture into frame.encoder. */
  virtual void renderMetal(const MetalFrame& frame) = 0;
  /** After the surface's pass, the component's painting included, before it is
   *  shown: a copy of frame.texture, for example. */
  virtual void finishMetal(const MetalFrame&) {}
  /** Release what metalContextCreated made. */
  virtual void metalContextClosing() {}
};

/** Enum values of Metal's that this header needs, by Apple's names. */
namespace metaldetail {
constexpr unsigned long kPixelFormatRGBA8Unorm = 70, kPixelFormatBGRA8Unorm = 80,
                        kPixelFormatDepth32Float = 252;
constexpr unsigned long kLoadActionDontCare = 0, kLoadActionClear = 2;
constexpr unsigned long kStoreActionDontCare = 0, kStoreActionStore = 1,
                        kStoreActionMultisampleResolve = 2;
constexpr unsigned long kTextureType2DMultisample = 4, kStorageModePrivate = 2,
                        kTextureUsageRenderTarget = 4;
constexpr unsigned long kBlendFactorOne = 1, kBlendFactorOneMinusSourceAlpha = 5;
constexpr unsigned long kCompareFunctionAlways = 7, kPrimitiveTypeTriangle = 3;
} // namespace metaldetail

#if defined(SONORE_METAL)
namespace metaldetail {

struct Region {
  unsigned long x, y, z, width, height, depth;
};
struct Viewport {
  double x, y, width, height, near_, far_;
};
struct Scissor {
  unsigned long x, y, width, height;
};
struct ClearColor {
  double red, green, blue, alpha;
};

inline SEL sel(const char* name) { return sel_registerName(name); }

/** Without one, what Metal autoreleases on a thread of ours -- a drawable and
 *  a command buffer a frame -- is never let go of. */
struct Pool {
  Pool() : pool(cocoa::msg<id>(cocoa::msg<id>(cocoa::cls("NSAutoreleasePool"), sel("alloc")), sel("init"))) {}
  ~Pool() { cocoa::msg<void>(pool, sel("drain")); }
  Pool(const Pool&) = delete;
  Pool& operator=(const Pool&) = delete;
  id pool;
};

inline id string(const char* utf8) {
  return cocoa::msg<id>(cocoa::cls("NSString"), sel("stringWithUTF8String:"), utf8);
}
inline std::string text(id nsString) {
  const char* c = nsString ? cocoa::msg<const char*>(nsString, sel("UTF8String")) : nullptr;
  return c ? c : "";
}
inline void letGo(id& object) {
  if (object) cocoa::msg<void>(object, sel("release"));
  object = nullptr;
}

/** +1, or null: a Mac with no Metal device, which is a virtual machine. */
inline id systemDefaultDevice() {
  static void* const metal = dlopen("/System/Library/Frameworks/Metal.framework/Metal", RTLD_LAZY);
  static void* const quartz = dlopen("/System/Library/Frameworks/QuartzCore.framework/QuartzCore", RTLD_LAZY);
  if (!metal || !quartz) return nullptr;
  using Create = id (*)();
  static const Create create = reinterpret_cast<Create>(dlsym(metal, "MTLCreateSystemDefaultDevice"));
  return create ? create() : nullptr;
}

class NativeSurface;

inline NativeSurface* surfaceOfView(id view) {
  void* value = nullptr;
  object_getInstanceVariable(view, "sonoreMetalSurface", &value);
  return static_cast<NativeSurface*>(value);
}
inline BOOL viewYes(id, SEL) { return YES; }
/** nil: the click is not ours, so AppKit keeps looking -- and finds the
 *  editor's view underneath, whose component tree handles it. */
inline id viewHitTest(id, SEL, cocoa::CGPoint2) { return nullptr; }
inline id viewMakeBackingLayer(id self, SEL);
inline void viewTick(id self, SEL, id);
inline void viewMovedToSuperview(id self, SEL);

/** Two classes: the view that shows the Metal layer, and the one around it
 *  that clips it and hears the editor going. */
inline Class registeredViewClass(bool metalView) {
  const auto make = [](bool shows) {
    // Unique to this binary, for the reason NativeWindowCocoa gives.
    char name[96];
    std::snprintf(name, sizeof(name), "SonoreMetal%s_%llx", shows ? "View" : "Clip",
                  (unsigned long long) (uintptr_t) (void*) &viewYes);
    if (Class existing = objc_getClass(name)) return existing;
    apple::stayLoaded((const void*) &viewYes); // its methods are our code
    Class c = objc_allocateClassPair((Class) cocoa::cls("NSView"), name, 0);
    if (!c) return (Class) objc_getClass(name);
    class_addIvar(c, "sonoreMetalSurface", sizeof(void*), 3, "^v");
    class_addMethod(c, sel("isFlipped"), (IMP) viewYes, "c@:");
    class_addMethod(c, sel("hitTest:"), (IMP) viewHitTest, "@@:{CGPoint=dd}");
    if (shows) {
      class_addMethod(c, sel("isOpaque"), (IMP) viewYes, "c@:");
      class_addMethod(c, sel("makeBackingLayer"), (IMP) viewMakeBackingLayer, "@@:");
      class_addMethod(c, sel("sonoreMetalTick:"), (IMP) viewTick, "v@:@");
    } else {
      class_addMethod(c, sel("viewDidMoveToSuperview"), (IMP) viewMovedToSuperview, "v@:");
    }
    objc_registerClassPair(c);
    return c;
  };
  static const Class shows = make(true), clips = make(false);
  return metalView ? shows : clips;
}

/** The view and its CAMetalLayer. Message thread, but for the layer. */
class NativeSurface {
public:
  NativeSurface() {}
  NativeSurface(const NativeSurface&) = delete;
  NativeSurface& operator=(const NativeSurface&) = delete;
  ~NativeSurface() { destroy(); }

  std::function<void()> onTick, onDestroyed;

  bool create(void* parent, id device, bool readable, std::string& error) {
    destroy();
    layer_ = cocoa::msg<id>(cocoa::msg<id>(cocoa::cls("CAMetalLayer"), sel("alloc")), sel("init"));
    if (!layer_) {
      error = "a CAMetalLayer could not be created";
      return false;
    }
    cocoa::msg<void>(layer_, sel("setDevice:"), device);
    cocoa::msg<void>(layer_, sel("setPixelFormat:"), kPixelFormatBGRA8Unorm);
    cocoa::msg<void>(layer_, sel("setFramebufferOnly:"), (BOOL) (readable ? NO : YES));
    cocoa::msg<void>(layer_, sel("setOpaque:"), (BOOL) YES);

    using InitFrame = id (*)(id, SEL, cocoa::CGRect2);
    const auto makeView = [](bool shows) {
      return reinterpret_cast<InitFrame>(objc_msgSend)(
          cocoa::msg<id>((id) registeredViewClass(shows), sel("alloc")), sel("initWithFrame:"),
          cocoa::CGRect2{{0.0, 0.0}, {1.0, 1.0}});
    };
    view_ = makeView(true);
    clip_ = makeView(false);
    if (!view_ || !clip_) {
      error = "the Metal view could not be created";
      destroy();
      return false;
    }
    object_setInstanceVariable(view_, "sonoreMetalSurface", this); // makeBackingLayer asks for it
    cocoa::msg<void>(view_, sel("setWantsLayer:"), (BOOL) YES);
    cocoa::msg<void>(view_, sel("setLayerContentsRedrawPolicy:"), 0l); // never: the frames are ours
    cocoa::msg<void>(view_, sel("setHidden:"), (BOOL) YES);
    cocoa::msg<void>(clip_, sel("setWantsLayer:"), (BOOL) YES);
    if (id around = cocoa::msg<id>(clip_, sel("layer")))
      cocoa::msg<void>(around, sel("setMasksToBounds:"), (BOOL) YES);
    if (cocoa::msg<BOOL>(clip_, sel("respondsToSelector:"), sel("setClipsToBounds:")))
      cocoa::msg<void>(clip_, sel("setClipsToBounds:"), (BOOL) YES);
    cocoa::msg<void>(clip_, sel("addSubview:"), view_);
    cocoa::msg<void>((id) parent, sel("addSubview:"), clip_);
    // From here on, out of the editor's view is gone: see movedToSuperview().
    object_setInstanceVariable(clip_, "sonoreMetalSurface", this);

    using Sched = id (*)(id, SEL, double, id, SEL, id, BOOL);
    timer_ = reinterpret_cast<Sched>(objc_msgSend)(
        cocoa::cls("NSTimer"), sel("scheduledTimerWithTimeInterval:target:selector:userInfo:repeats:"),
        1.0 / 60.0, view_, sel("sonoreMetalTick:"), (id) nullptr, (BOOL) YES);
    cocoa::keepTickingInEveryMode(timer_);
    return true;
  }

  void destroy() {
    if (timer_) cocoa::msg<void>(timer_, sel("invalidate"));
    timer_ = nullptr;
    for (id* view : {&clip_, &view_}) {
      if (!*view) continue;
      object_setInstanceVariable(*view, "sonoreMetalSurface", nullptr);
      cocoa::msg<void>(*view, sel("removeFromSuperview"));
      letGo(*view);
    }
    letGo(layer_);
    last_ = surfacedetail::SurfaceBounds();
  }

  /** macOS lays out in POINTS; only the drawable is multiplied. */
  float scale() const {
    id window = view_ ? cocoa::msg<id>(view_, sel("window")) : (id) nullptr;
    const double s = window ? cocoa::msg<double>(window, sel("backingScaleFactor")) : 1.0;
    return s > 0.0 ? (float) s : 1.0f;
  }

  void setBounds(const surfacedetail::SurfaceBounds& b, float scale) {
    if (!view_ || (b == last_ && scale == lastScale_)) return;
    last_ = b;
    lastScale_ = scale;
    const PixelRect seen = b.clipped ? b.clip : PixelRect(0, 0, b.w, b.h);
    using SetFrame = void (*)(id, SEL, cocoa::CGRect2);
    const SetFrame setFrame = reinterpret_cast<SetFrame>(objc_msgSend);
    setFrame(clip_, sel("setFrame:"),
             {{(double) (b.x + seen.x), (double) (b.y + seen.y)},
              {(double) (seen.w > 0 ? seen.w : 1), (double) (seen.h > 0 ? seen.h : 1)}});
    setFrame(view_, sel("setFrame:"),
             {{(double) -seen.x, (double) -seen.y},
              {(double) (b.w > 0 ? b.w : 1), (double) (b.h > 0 ? b.h : 1)}});
    cocoa::msg<void>(layer_, sel("setContentsScale:"), (double) scale);
    cocoa::msg<void>(view_, sel("setHidden:"), (BOOL) (b.visible ? NO : YES));
  }

  id layer() const { return layer_; }
  id view() const { return view_; }

  void tickFromView() {
    if (onTick) onTick();
  }
  /** The editor's view went, and its subviews with it. Ours are retained, so
   *  they are still here -- in nothing, with a render thread drawing. */
  void movedToSuperview() {
    if (!cocoa::msg<id>(clip_, sel("superview")) && onDestroyed) onDestroyed();
  }

private:
  id layer_ = nullptr, view_ = nullptr, clip_ = nullptr, timer_ = nullptr;
  surfacedetail::SurfaceBounds last_;
  float lastScale_ = 0.0f;
};

inline id viewMakeBackingLayer(id self, SEL) {
  NativeSurface* s = surfaceOfView(self);
  return s ? s->layer() : cocoa::msg<id>(cocoa::cls("CALayer"), sel("layer"));
}
inline void viewTick(id self, SEL, id) {
  if (NativeSurface* s = surfaceOfView(self)) s->tickFromView();
}
inline void viewMovedToSuperview(id self, SEL) {
  if (NativeSurface* s = surfaceOfView(self)) s->movedToSuperview();
}

/** A triangle over the whole surface with the component's painting on it. */
inline const char* overlaySource() {
  return "#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "struct V { float4 position [[position]]; float2 at; };\n"
         "vertex V sonoreOverlayVertex(uint i [[vertex_id]]) {\n"
         "  V v;\n"
         "  v.at = float2((i << 1) & 2, i & 2);\n"
         "  v.position = float4(v.at.x * 2 - 1, 1 - v.at.y * 2, 0, 1);\n"
         "  return v;\n"
         "}\n"
         "fragment float4 sonoreOverlayFragment(V v [[stage_in]], texture2d<float> t [[texture(0)]]) {\n"
         "  constexpr sampler s(filter::linear, address::clamp_to_edge);\n"
         "  return t.sample(s, v.at);\n"
         "}\n";
}

} // namespace metaldetail
#endif // SONORE_METAL

/**
 * A Metal surface attached to a component in a native editor on macOS.
 *
 * Configure it, then attachTo the component and the native window it is shown
 * in: in a plugin's editor AudioProcessorEditor::nativeWindow(), from its
 * editorTick(); in a window of your own its handle(). detach() before the
 * component goes away; the destructor detaches too, which covers a context
 * held as a member of the component it draws.
 *
 * The surface follows the component's position, size, visibility and ancestor
 * clip, and lets every click through to the component tree. Frames are drawn
 * on a thread of the context's own. When the host destroys the editor's window
 * first, the renderer is closed inside that destruction, on its thread.
 */
class MetalContext {
public:
  /** Frames the GPU may be behind: how many MetalFrame::slot values there are. */
  static constexpr int kFramesInFlight = 3;

  /** Unattached, with no renderer: no depth buffer, no multisampling, vsync. */
  MetalContext() {}
  /** Not copyable: a context is one surface and one thread. */
  MetalContext(const MetalContext&) = delete;
  /** Not copyable. */
  MetalContext& operator=(const MetalContext&) = delete;
  /** Detaches: the renderer's closing call runs first if it has not. */
  ~MetalContext() { detach(); }

  // ── Configuration: these take effect at the next attachTo ────────────────

  /** Not owned. Set it before attachTo, and not while attached. */
  void setRenderer(MetalRenderer* renderer) {
    if (!surface_) renderer_ = renderer;
  }
  /** The renderer set, or null: the surface then shows the clear colour. */
  MetalRenderer* renderer() const { return renderer_; }
  /** The id<MTLDevice> to draw with; null, the default, for the system's own
   *  choice. Retained while attached. */
  void setDevice(void* device) { wantedDevice_ = device; }
  /** A 32-bit float depth buffer, cleared to 1 each frame. A pipeline of
   *  yours must then name depthPixelFormat(). */
  void setDepthBufferEnabled(bool enabled) { wantsDepth_ = enabled; }
  /** Samples per pixel: 1, 2, 4 or 8. A count the device lacks is lowered to
   *  one it has, which sampleCount() reports: give that to your pipelines. */
  void setSampleCount(int samples) { wantedSamples_ = samples; }
  /** Lets finishMetal read frame.texture. Off by default, as it costs. */
  void setTextureReadable(bool readable) { readable_ = readable; }

  // ── Configuration: any time ──────────────────────────────────────────────

  /** What each frame starts as; black to begin with. The surface is opaque:
   *  the colour's own alpha is not used. */
  void setClearColour(Colour colour) { clear_ = (uint32_t) colour.r << 16 | (uint32_t) colour.g << 8 | colour.b; }
  /** Whether the component's own paint() and children are drawn over the
   *  picture. On by default. */
  void setComponentPaintingEnabled(bool enabled) {
    componentPainting_ = enabled;
    triggerRepaint();
  }
  /** Whether the component's painting is drawn over the picture. */
  bool isComponentPaintingEnabled() const { return componentPainting_; }
  /** Render frame after frame rather than only when triggerRepaint asks. */
  void setContinuousRepainting(bool continuous) {
    continuous_ = continuous;
    wake_.notify_one();
  }
  /** Whether frames follow one another without triggerRepaint. Off by
   *  default. */
  bool isContinuouslyRepainting() const { return continuous_; }
  /** Wait for the display between frames: on by default. Off, continuous
   *  frames still come at most every 4 ms. */
  void setVsyncEnabled(bool enabled) {
    vsync_ = enabled;
    triggerRepaint();
  }
  /** Whether frames wait for the display. */
  bool isVsyncEnabled() const { return vsync_; }

  // ── Attaching: message thread ────────────────────────────────────────────

  /** Create the surface over `component` inside `nativeParent`, an NSView*,
   *  and start drawing. False with lastError() set when there is no Metal;
   *  the component then simply shows its own painting. */
  bool attachTo(Component& component, void* nativeParent) {
    detach();
    error_.clear();
#if defined(SONORE_METAL)
    if (!nativeParent) {
      error_ = "attachTo needs the native window the component is shown in";
      return false;
    }
    const metaldetail::Pool pool;
    if (!createObjects()) {
      releaseObjects();
      return false;
    }
    std::unique_ptr<metaldetail::NativeSurface> surface(new metaldetail::NativeSurface());
    surface->onTick = [this]() { tick(); };
    surface->onDestroyed = [this]() { surfaceDestroyed(); };
    if (!surface->create(nativeParent, device_, readable_, error_)) {
      releaseObjects();
      return false;
    }
    surface_ = std::move(surface);
    component_ = &component;
    surfaceGone_ = false;
    frameCount_ = 0;
    tick(); // so the first frame has the component's painting
    stop_ = false;
    thread_ = std::thread([this]() { threadMain(); });
    triggerRepaint();
    return true;
#else
    (void) component;
    (void) nativeParent;
    error_ = unavailableReason();
    return false;
#endif
  }

  /** Stop drawing, let the renderer release its objects, and remove the
   *  surface. Safe to call twice, and after the host destroyed the window.
   *  Does nothing from a renderer's callback: it would wait for itself. */
  void detach() {
#if defined(SONORE_METAL)
    if (!surface_) return;
    if (threadId_.load() == std::this_thread::get_id()) return;
    stopThread();
    surface_->destroy();
    surface_.reset();
    releaseObjects();
    painted_.clear();
    upload_ = Bitmap();
#endif
    component_ = nullptr;
    surfaceGone_ = false;
    visible_ = false;
  }

  /** Attached, to a window that still exists. */
  bool isAttached() const { return surface_ != nullptr && !surfaceGone_; }
  /** The component given to attachTo, until detach. */
  Component* targetComponent() const { return component_; }
  /** Why the last attachTo failed. */
  const std::string& lastError() const { return error_; }
  /** Empty where Metal can be used; otherwise why it cannot. */
  static std::string unavailableReason() {
#if defined(SONORE_METAL)
    id device = metaldetail::systemDefaultDevice();
    if (!device) return "this Mac has no Metal device";
    metaldetail::letGo(device);
    return "";
#else
    return "Metal is macOS's: use OpenGLContext here";
#endif
  }

  /** Ask for a frame. Any thread; never blocks. */
  void triggerRepaint() {
    repaint_ = true;
    wake_.notify_one();
  }

  // ── For the renderer ─────────────────────────────────────────────────────

  /** id<MTLDevice>; null when not attached. */
  void* device() const { return (void*) device_; }
  /** id<MTLCommandQueue>; null when not attached. */
  void* commandQueue() const { return (void*) queue_; }
  /** The NSView* the picture is in; null when not attached. */
  void* nativeSurfaceHandle() const {
#if defined(SONORE_METAL)
    return surface_ ? (void*) surface_->view() : nullptr;
#else
    return nullptr;
#endif
  }
  /** "Apple M1", "Intel Iris Graphics" -- for a log line. */
  const std::string& deviceName() const { return deviceName_; }
  /** MTLPixelFormat of the surface, for a pipeline's colour attachment 0. */
  static constexpr unsigned long pixelFormat() { return metaldetail::kPixelFormatBGRA8Unorm; }
  /** MTLPixelFormat of the depth buffer; 0, which is Invalid, without one. */
  unsigned long depthPixelFormat() const {
    return hasDepth_ ? metaldetail::kPixelFormatDepth32Float : 0ul;
  }
  /** Samples per pixel the surface has, for a pipeline's sampleCount. */
  int sampleCount() const { return samples_; }
  /** Frames shown since attachTo. */
  uint64_t frameCount() const { return frameCount_; }

  /** Compile Metal Shading Language: an id<MTLLibrary> that release() lets go
   *  of, or null with the compiler's messages in `error`. Any thread. */
  void* newLibrary(const std::string& source, std::string* error = nullptr) const {
#if defined(SONORE_METAL)
    if (error) error->clear();
    if (!device_) return nullptr;
    const metaldetail::Pool pool;
    id problem = nullptr;
    id library = cocoa::msg<id>(device_, metaldetail::sel("newLibraryWithSource:options:error:"),
                                metaldetail::string(source.c_str()), (id) nullptr, &problem);
    if (!library && error)
      *error = metaldetail::text(
          problem ? cocoa::msg<id>(problem, metaldetail::sel("localizedDescription")) : (id) nullptr);
    return (void*) library;
#else
    (void) source;
    if (error) *error = unavailableReason();
    return nullptr;
#endif
  }
  /** A bitmap as an RGBA id<MTLTexture>, its alpha premultiplied as it is in a
   *  Bitmap. release() lets go of it. Any thread. */
  void* newTexture(const Bitmap& bitmap) const {
#if defined(SONORE_METAL)
    if (!device_ || bitmap.isEmpty()) return nullptr;
    const metaldetail::Pool pool;
    const unsigned long w = (unsigned long) bitmap.width(), h = (unsigned long) bitmap.height();
    id how = cocoa::msg<id>(
        cocoa::cls("MTLTextureDescriptor"),
        metaldetail::sel("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"),
        metaldetail::kPixelFormatRGBA8Unorm, w, h, (BOOL) NO);
    id texture = cocoa::msg<id>(device_, metaldetail::sel("newTextureWithDescriptor:"), how);
    if (texture)
      cocoa::msg<void>(texture, metaldetail::sel("replaceRegion:mipmapLevel:withBytes:bytesPerRow:"),
                       metaldetail::Region{0, 0, 0, w, h, 1}, 0ul, (const void*) bitmap.data(), w * 4ul);
    return (void*) texture;
#else
    (void) bitmap;
    return nullptr;
#endif
  }
  /** Let go of a Metal object made with a new... call. Null is fine. */
  static void release(void* object) {
#if defined(SONORE_METAL)
    id held = (id) object;
    metaldetail::letGo(held);
#else
    (void) object;
#endif
  }

private:
#if defined(SONORE_METAL)
  bool createObjects() {
    using metaldetail::sel;
    device_ = wantedDevice_ ? cocoa::msg<id>((id) wantedDevice_, sel("retain"))
                            : metaldetail::systemDefaultDevice();
    if (!device_) {
      error_ = "this Mac has no Metal device";
      return false;
    }
    deviceName_ = metaldetail::text(cocoa::msg<id>(device_, sel("name")));
    samples_ = 1;
    for (int n : {8, 4, 2})
      if (samples_ == 1 && n <= wantedSamples_ &&
          cocoa::msg<BOOL>(device_, sel("supportsTextureSampleCount:"), (unsigned long) n))
        samples_ = n;
    hasDepth_ = wantsDepth_;
    queue_ = cocoa::msg<id>(device_, sel("newCommandQueue"));
    if (!queue_) {
      error_ = "the Metal device gave no command queue";
      return false;
    }
    return createOverlay();
  }

  bool createOverlay() {
    using metaldetail::sel;
    std::string why;
    id library = (id) newLibrary(metaldetail::overlaySource(), &why);
    if (!library) {
      error_ = "the overlay's shaders did not compile: " + why;
      return false;
    }
    id vertex = cocoa::msg<id>(library, sel("newFunctionWithName:"), metaldetail::string("sonoreOverlayVertex"));
    id fragment = cocoa::msg<id>(library, sel("newFunctionWithName:"), metaldetail::string("sonoreOverlayFragment"));
    id how = cocoa::msg<id>(cocoa::msg<id>(cocoa::cls("MTLRenderPipelineDescriptor"), sel("alloc")), sel("init"));
    cocoa::msg<void>(how, sel("setVertexFunction:"), vertex);
    cocoa::msg<void>(how, sel("setFragmentFunction:"), fragment);
    cocoa::msg<void>(how, sel("setRasterSampleCount:"), (unsigned long) samples_);
    cocoa::msg<void>(how, sel("setDepthAttachmentPixelFormat:"), depthPixelFormat());
    id colour = cocoa::msg<id>(cocoa::msg<id>(how, sel("colorAttachments")), sel("objectAtIndexedSubscript:"), 0ul);
    cocoa::msg<void>(colour, sel("setPixelFormat:"), pixelFormat());
    // Premultiplied, as a Bitmap is.
    cocoa::msg<void>(colour, sel("setBlendingEnabled:"), (BOOL) YES);
    cocoa::msg<void>(colour, sel("setSourceRGBBlendFactor:"), metaldetail::kBlendFactorOne);
    cocoa::msg<void>(colour, sel("setSourceAlphaBlendFactor:"), metaldetail::kBlendFactorOne);
    cocoa::msg<void>(colour, sel("setDestinationRGBBlendFactor:"), metaldetail::kBlendFactorOneMinusSourceAlpha);
    cocoa::msg<void>(colour, sel("setDestinationAlphaBlendFactor:"), metaldetail::kBlendFactorOneMinusSourceAlpha);
    id problem = nullptr;
    overlayPipeline_ = cocoa::msg<id>(device_, sel("newRenderPipelineStateWithDescriptor:error:"), how, &problem);
    if (!overlayPipeline_)
      error_ = "the overlay's pipeline could not be made: " +
               metaldetail::text(problem ? cocoa::msg<id>(problem, sel("localizedDescription")) : (id) nullptr);
    for (id* made : {&how, &fragment, &vertex, &library}) metaldetail::letGo(*made);
    if (overlayPipeline_ && hasDepth_) {
      id depth = cocoa::msg<id>(cocoa::msg<id>(cocoa::cls("MTLDepthStencilDescriptor"), sel("alloc")), sel("init"));
      cocoa::msg<void>(depth, sel("setDepthCompareFunction:"), metaldetail::kCompareFunctionAlways);
      overlayDepth_ = cocoa::msg<id>(device_, sel("newDepthStencilStateWithDescriptor:"), depth);
      metaldetail::letGo(depth);
    }
    return overlayPipeline_ != nullptr;
  }

  /** With no render thread. */
  void releaseObjects() {
    for (id* held : {&overlayTexture_, &overlayDepth_, &overlayPipeline_, &multisampled_, &depthTexture_, &queue_,
                     &device_})
      metaldetail::letGo(*held);
    attachmentWidth_ = attachmentHeight_ = layerWidth_ = layerHeight_ = 0;
    overlayEmpty_ = true;
    appliedVsync_ = true; // as a new layer is
  }

  // ── Message thread ───────────────────────────────────────────────────────

  void tick() {
    if (!surface_ || surfaceGone_) return;
    follow();
    if (componentPainting_ && visible_ && painted_.paintIfDue(*component_, width_, height_, scale_))
      triggerRepaint();
  }

  void follow() {
    const float s = surface_->scale();
    const surfacedetail::Placement p = surfacedetail::placementOf(*component_, s, /*inPoints=*/true);
    surface_->setBounds(p.bounds, s);
    const bool changed = p.deviceWidth != width_ || p.deviceHeight != height_ ||
                         p.bounds.visible != visible_ || s != scale_;
    scale_ = s;
    width_ = p.deviceWidth;
    height_ = p.deviceHeight;
    visible_ = p.bounds.visible;
    if (changed) {
      painted_.paintSoon();
      triggerRepaint();
    }
  }

  void surfaceDestroyed() {
    if (surfaceGone_) return;
    surfaceGone_ = true;
    visible_ = false;
    stopThread();
  }

  void stopThread() {
    if (!thread_.joinable()) return;
    {
      std::lock_guard<std::mutex> lock(lock_);
      stop_ = true;
    }
    wake_.notify_all();
    thread_.join();
  }

  // ── Render thread ────────────────────────────────────────────────────────

  void threadMain() {
    threadId_ = std::this_thread::get_id();
    if (renderer_) {
      const metaldetail::Pool pool;
      renderer_->metalContextCreated(*this);
    }
    auto next = std::chrono::steady_clock::now();
    while (waitForWork(next)) {
      const bool wanted = repaint_.exchange(false);
      if (!visible_ || !(wanted || continuous_)) {
        next = std::chrono::steady_clock::now() + std::chrono::milliseconds(20);
        continue;
      }
      if (renderFrame()) {
        next = std::chrono::steady_clock::now() + std::chrono::milliseconds(continuous_ ? 4 : 0);
      } else {
        repaint_ = true; // no drawable: the picture is still owed
        next = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
      }
    }
    for (int i = 0; i < kFramesInFlight; ++i) finishSlot(i);
    if (renderer_) {
      const metaldetail::Pool pool;
      renderer_->metalContextClosing();
    }
    threadId_ = std::thread::id();
  }

  /** False to stop. A wake-up may be lost between the check and the wait, as
   *  triggerRepaint takes no lock: the timeout bounds that. */
  bool waitForWork(std::chrono::steady_clock::time_point notBefore) {
    std::unique_lock<std::mutex> lock(lock_);
    for (;;) {
      if (stop_) return false;
      const auto now = std::chrono::steady_clock::now();
      if (now < notBefore)
        wake_.wait_until(lock, notBefore);
      else if (visible_ && (repaint_ || continuous_))
        return true;
      else
        wake_.wait_for(lock, std::chrono::milliseconds(20));
    }
  }

  void finishSlot(int slot) {
    if (!inFlight_[slot]) return;
    cocoa::msg<void>(inFlight_[slot], metaldetail::sel("waitUntilCompleted"));
    metaldetail::letGo(inFlight_[slot]);
  }

  bool renderFrame() {
    using metaldetail::sel;
    const metaldetail::Pool pool;
    const int w = width_, h = height_;
    if (w <= 0 || h <= 0) return true;
    id layer = surface_->layer();
    if (w != layerWidth_ || h != layerHeight_) {
      using SetSize = void (*)(id, SEL, cocoa::CGSize2);
      reinterpret_cast<SetSize>(objc_msgSend)(layer, sel("setDrawableSize:"), {(double) w, (double) h});
      layerWidth_ = w;
      layerHeight_ = h;
    }
    const bool vsync = vsync_;
    if (vsync != appliedVsync_) {
      cocoa::msg<void>(layer, sel("setDisplaySyncEnabled:"), (BOOL) (vsync ? YES : NO));
      appliedVsync_ = vsync;
    }

    MetalFrame f;
    f.index = frameCount_;
    f.slot = (int) (f.index % (uint64_t) kFramesInFlight);
    finishSlot(f.slot);
    id drawable = cocoa::msg<id>(layer, sel("nextDrawable"));
    if (!drawable) return false;
    id texture = cocoa::msg<id>(drawable, sel("texture"));
    id commands = cocoa::msg<id>(queue_, sel("commandBuffer"));
    if (!texture || !commands) return false;
    f.device = (void*) device_;
    f.commandQueue = (void*) queue_;
    f.commandBuffer = (void*) commands;
    f.texture = (void*) texture;
    f.width = (int) cocoa::msg<unsigned long>(texture, sel("width"));
    f.height = (int) cocoa::msg<unsigned long>(texture, sel("height"));
    f.scale = scale_;
    if (!makeAttachments(f.width, f.height)) return false;

    if (renderer_) renderer_->prepareMetal(f);
    id encoder = cocoa::msg<id>(commands, sel("renderCommandEncoderWithDescriptor:"), passInto(texture));
    if (!encoder) return false;
    setWholeViewport(encoder, f);
    f.encoder = (void*) encoder;
    if (renderer_) renderer_->renderMetal(f);
    f.encoder = nullptr;
    if (componentPainting_) drawOverlay(encoder, f);
    cocoa::msg<void>(encoder, sel("endEncoding"));
    if (renderer_) renderer_->finishMetal(f);
    cocoa::msg<void>(commands, sel("presentDrawable:"), drawable);
    cocoa::msg<void>(commands, sel("commit"));
    inFlight_[f.slot] = cocoa::msg<id>(commands, sel("retain"));
    ++frameCount_;
    return true;
  }

  bool makeAttachments(int w, int h) {
    if (w == attachmentWidth_ && h == attachmentHeight_) return true;
    metaldetail::letGo(multisampled_);
    metaldetail::letGo(depthTexture_);
    if (samples_ > 1) multisampled_ = newAttachment(pixelFormat(), w, h);
    if (hasDepth_) depthTexture_ = newAttachment(depthPixelFormat(), w, h);
    if ((samples_ > 1 && !multisampled_) || (hasDepth_ && !depthTexture_)) return false;
    attachmentWidth_ = w;
    attachmentHeight_ = h;
    return true;
  }

  id newAttachment(unsigned long format, int w, int h) {
    using metaldetail::sel;
    id how = cocoa::msg<id>(cocoa::cls("MTLTextureDescriptor"),
                            sel("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"), format,
                            (unsigned long) w, (unsigned long) h, (BOOL) NO);
    if (samples_ > 1) {
      cocoa::msg<void>(how, sel("setTextureType:"), metaldetail::kTextureType2DMultisample);
      cocoa::msg<void>(how, sel("setSampleCount:"), (unsigned long) samples_);
    }
    cocoa::msg<void>(how, sel("setStorageMode:"), metaldetail::kStorageModePrivate);
    cocoa::msg<void>(how, sel("setUsage:"), metaldetail::kTextureUsageRenderTarget);
    return cocoa::msg<id>(device_, sel("newTextureWithDescriptor:"), how);
  }

  id passInto(id texture) {
    using metaldetail::sel;
    id pass = cocoa::msg<id>(cocoa::cls("MTLRenderPassDescriptor"), sel("renderPassDescriptor"));
    id colour = cocoa::msg<id>(cocoa::msg<id>(pass, sel("colorAttachments")), sel("objectAtIndexedSubscript:"), 0ul);
    cocoa::msg<void>(colour, sel("setTexture:"), multisampled_ ? multisampled_ : texture);
    if (multisampled_) cocoa::msg<void>(colour, sel("setResolveTexture:"), texture);
    cocoa::msg<void>(colour, sel("setLoadAction:"), metaldetail::kLoadActionClear);
    cocoa::msg<void>(colour, sel("setStoreAction:"),
                     multisampled_ ? metaldetail::kStoreActionMultisampleResolve : metaldetail::kStoreActionStore);
    const uint32_t c = clear_;
    using SetClear = void (*)(id, SEL, metaldetail::ClearColor);
    reinterpret_cast<SetClear>(objc_msgSend)(
        colour, sel("setClearColor:"),
        {((c >> 16) & 255u) / 255.0, ((c >> 8) & 255u) / 255.0, (c & 255u) / 255.0, 1.0});
    if (depthTexture_) {
      id depth = cocoa::msg<id>(pass, sel("depthAttachment"));
      cocoa::msg<void>(depth, sel("setTexture:"), depthTexture_);
      cocoa::msg<void>(depth, sel("setLoadAction:"), metaldetail::kLoadActionClear);
      cocoa::msg<void>(depth, sel("setStoreAction:"), metaldetail::kStoreActionDontCare);
      cocoa::msg<void>(depth, sel("setClearDepth:"), 1.0);
    }
    return pass;
  }

  static void setWholeViewport(id encoder, const MetalFrame& f) {
    using SetViewport = void (*)(id, SEL, metaldetail::Viewport);
    reinterpret_cast<SetViewport>(objc_msgSend)(encoder, metaldetail::sel("setViewport:"),
                                                {0.0, 0.0, (double) f.width, (double) f.height, 0.0, 1.0});
  }

  /** Every state the renderer may have left set that would spoil it is put
   *  back first. */
  void drawOverlay(id encoder, const MetalFrame& f) {
    using metaldetail::sel;
    if (painted_.take(upload_, overlayEmpty_) && !overlayEmpty_) {
      // A new texture rather than new pixels in the old one, which the GPU may
      // still be reading for an earlier frame.
      metaldetail::letGo(overlayTexture_);
      overlayTexture_ = (id) newTexture(upload_);
    }
    if (overlayEmpty_ || !overlayTexture_) return;
    setWholeViewport(encoder, f);
    using SetScissor = void (*)(id, SEL, metaldetail::Scissor);
    reinterpret_cast<SetScissor>(objc_msgSend)(encoder, sel("setScissorRect:"),
                                               {0, 0, (unsigned long) f.width, (unsigned long) f.height});
    cocoa::msg<void>(encoder, sel("setCullMode:"), 0ul);
    cocoa::msg<void>(encoder, sel("setTriangleFillMode:"), 0ul);
    if (overlayDepth_) cocoa::msg<void>(encoder, sel("setDepthStencilState:"), overlayDepth_);
    cocoa::msg<void>(encoder, sel("setRenderPipelineState:"), overlayPipeline_);
    cocoa::msg<void>(encoder, sel("setFragmentTexture:atIndex:"), overlayTexture_, 0ul);
    cocoa::msg<void>(encoder, sel("drawPrimitives:vertexStart:vertexCount:"), metaldetail::kPrimitiveTypeTriangle,
                     0ul, 3ul);
  }

  std::unique_ptr<metaldetail::NativeSurface> surface_;
  id device_ = nullptr, queue_ = nullptr;
  id overlayPipeline_ = nullptr, overlayDepth_ = nullptr;
  // The render thread's
  id overlayTexture_ = nullptr, multisampled_ = nullptr, depthTexture_ = nullptr;
  id inFlight_[kFramesInFlight] = {};
  int attachmentWidth_ = 0, attachmentHeight_ = 0, layerWidth_ = 0, layerHeight_ = 0;
  bool overlayEmpty_ = true;
  bool appliedVsync_ = true;
  Bitmap upload_;
  surfacedetail::PaintedComponent painted_;
#else
  void *surface_ = nullptr, *device_ = nullptr, *queue_ = nullptr;
#endif

  MetalRenderer* renderer_ = nullptr;
  Component* component_ = nullptr;
  bool surfaceGone_ = false;
  std::string error_, deviceName_;

  void* wantedDevice_ = nullptr;
  bool wantsDepth_ = false, readable_ = false, hasDepth_ = false;
  int wantedSamples_ = 1, samples_ = 1;
  std::atomic<uint32_t> clear_{0u};
  std::atomic<bool> componentPainting_{true}, continuous_{false}, vsync_{true};

  std::atomic<int> width_{0}, height_{0};
  std::atomic<float> scale_{1.0f};
  std::atomic<bool> visible_{false}, repaint_{false};
  std::atomic<uint64_t> frameCount_{0};
  std::thread thread_;
  std::atomic<std::thread::id> threadId_{std::thread::id()};
  std::mutex lock_;
  std::condition_variable wake_;
#if defined(SONORE_METAL)
  bool stop_ = false; // under lock_
#endif
};

} // namespace gfx
} // namespace sonore
