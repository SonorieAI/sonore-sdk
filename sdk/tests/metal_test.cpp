// SPDX-License-Identifier: Apache-2.0
// gfx/metal.h. On macOS everything runs on the machine's own GPU, in windows
// off every screen: pixels are read back from the drawable, and from the
// window server for the way up. Without a Metal device it says so and SKIPS.
// Elsewhere what is checked is that the same source compiles and that
// attachTo says why there is no Metal.
#include <sonore/gfx/metal.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace sonore::gfx;
using Box = sonore::gfx::Rect; // CoreServices has a Rect of its own

static int g_checks = 0, g_failures = 0;
static void check(bool ok, const char* what) {
  ++g_checks;
  if (!ok) ++g_failures;
  std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
}

struct Square : Component {
  std::atomic<bool> filled{true};
  void paint(Graphics& g) override {
    if (!filled) return;
    g.setColour(Colour{255, 255, 255, 255});
    g.fillRect(Box(0, 0, 10, 10));
    g.setColour(Colour{0, 0, 255, 128});
    g.fillRect(Box(10, 0, 10, 10));
  }
};

#if defined(SONORE_METAL)
#include <dirent.h>
#include <mach/mach.h>

static SEL sel(const char* n) { return sel_registerName(n); }

/** A window's content view, off every screen: nothing here is for anybody to
 *  see. */
static id makeHost(int w = 200, int h = 150) {
  id window = cocoa::msg<id>(cocoa::cls("NSWindow"), sel("alloc"));
  using Init = id (*)(id, SEL, cocoa::CGRect2, unsigned long, unsigned long, BOOL);
  window = reinterpret_cast<Init>(objc_msgSend)(window, sel("initWithContentRect:styleMask:backing:defer:"),
                                                cocoa::CGRect2{{-4000, 200}, {(double) w, (double) h}}, 0ul, 2ul, NO);
  cocoa::msg<void>(window, sel("setReleasedWhenClosed:"), (BOOL) NO);
  cocoa::msg<void>(window, sel("orderBack:"), (id) nullptr);
  return cocoa::msg<id>(window, sel("contentView"));
}
static void closeHost(id view) {
  id window = cocoa::msg<id>(view, sel("window"));
  cocoa::msg<void>(window, sel("close"));
  cocoa::msg<void>(window, sel("release"));
}
static void pump(int ms) {
  const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
  do {
    const metaldetail::Pool pool;
    id at = cocoa::msg<id>(cocoa::cls("NSDate"), sel("dateWithTimeIntervalSinceNow:"), 0.003);
    cocoa::msg<BOOL>(cocoa::msg<id>(cocoa::cls("NSRunLoop"), sel("currentRunLoop")), sel("runMode:beforeDate:"),
                     metaldetail::string("kCFRunLoopDefaultMode"), at);
  } while (std::chrono::steady_clock::now() < until);
}
template <typename F>
static bool waitUntil(F done, int ms = 4000) {
  const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
  while (std::chrono::steady_clock::now() < until) {
    if (done()) return true;
    pump(2);
  }
  return done();
}
static cocoa::CGRect2 rectOf(id view, const char* what) { return cocoa::msgRect<cocoa::CGRect2>(view, sel(what)); }

struct Pixel {
  int r = -1, g = -1, b = -1;
  bool is(int R, int G, int B, int slack = 3) const {
    return std::abs(r - R) <= slack && std::abs(g - G) <= slack && std::abs(b - B) <= slack;
  }
};
struct Picture {
  int w = 0, h = 0;
  std::vector<uint8_t> bytes; // BGRA
  Pixel at(int x, int y) const {
    Pixel p;
    if (x < 0 || y < 0 || x >= w || y >= h) return p;
    const uint8_t* c = bytes.data() + ((size_t) y * (size_t) w + (size_t) x) * 4;
    p.b = c[0], p.g = c[1], p.r = c[2];
    return p;
  }
};

/** Red in the top left quarter, nearer than the green all over. Copies every
 *  frame out. */
struct Drawer : MetalRenderer {
  MetalContext* context = nullptr;
  void *pipeline = nullptr, *depth = nullptr;
  std::string compileError, badError;
  bool badRefused = false, messUp = false;
  std::atomic<int> created{0}, closed{0}, wrongOrder{0}, prepared{0};
  std::atomic<bool> encoderOnlyInRender{true};
  std::atomic<uint64_t> frames{0};
  std::thread::id thread, main = std::this_thread::get_id();
  std::mutex lock;
  Picture picture;
  id buffers[MetalContext::kFramesInFlight] = {};
  int bufferW[MetalContext::kFramesInFlight] = {}, bufferH[MetalContext::kFramesInFlight] = {};

  void metalContextCreated(MetalContext& c) override {
    ++created;
    context = &c;
    thread = std::this_thread::get_id();
    badRefused = c.newLibrary("this is not metal", &badError) == nullptr;
    void* library = c.newLibrary(
        "#include <metal_stdlib>\nusing namespace metal;\n"
        "struct V { float4 p [[position]]; float3 c; };\n"
        "vertex V vs(uint i [[vertex_id]], uint n [[instance_id]]) {\n"
        "  float2 q = float2(i == 1 || i == 2 || i == 4, i == 2 || i == 4 || i == 5); V v;\n"
        "  v.p = n == 0 ? float4(q.x - 1, q.y, 0.2, 1) : float4(q * 2 - 1, 0.8, 1);\n"
        "  v.c = n == 0 ? float3(1, 0, 0) : float3(0, 1, 0); return v; }\n"
        "fragment float4 fs(V v [[stage_in]]) { return float4(v.c, 1); }\n",
        &compileError);
    if (!library) return;
    id vs = cocoa::msg<id>((id) library, sel("newFunctionWithName:"), metaldetail::string("vs"));
    id fs = cocoa::msg<id>((id) library, sel("newFunctionWithName:"), metaldetail::string("fs"));
    id how = cocoa::msg<id>(cocoa::msg<id>(cocoa::cls("MTLRenderPipelineDescriptor"), sel("alloc")), sel("init"));
    cocoa::msg<void>(how, sel("setVertexFunction:"), vs);
    cocoa::msg<void>(how, sel("setFragmentFunction:"), fs);
    cocoa::msg<void>(how, sel("setRasterSampleCount:"), (unsigned long) c.sampleCount());
    cocoa::msg<void>(how, sel("setDepthAttachmentPixelFormat:"), c.depthPixelFormat());
    id colour = cocoa::msg<id>(cocoa::msg<id>(how, sel("colorAttachments")), sel("objectAtIndexedSubscript:"), 0ul);
    cocoa::msg<void>(colour, sel("setPixelFormat:"), MetalContext::pixelFormat());
    id problem = nullptr;
    pipeline = (void*) cocoa::msg<id>((id) c.device(), sel("newRenderPipelineStateWithDescriptor:error:"), how, &problem);
    id d = cocoa::msg<id>(cocoa::msg<id>(cocoa::cls("MTLDepthStencilDescriptor"), sel("alloc")), sel("init"));
    cocoa::msg<void>(d, sel("setDepthCompareFunction:"), 1ul); // less
    cocoa::msg<void>(d, sel("setDepthWriteEnabled:"), (BOOL) YES);
    depth = (void*) cocoa::msg<id>((id) c.device(), sel("newDepthStencilStateWithDescriptor:"), d);
    for (id o : {vs, fs, how, d}) MetalContext::release((void*) o);
    MetalContext::release(library);
  }
  void prepareMetal(const MetalFrame& f) override {
    ++prepared;
    if (f.encoder || !f.commandBuffer) encoderOnlyInRender = false;
  }
  void renderMetal(const MetalFrame& f) override {
    if (!created || closed || std::this_thread::get_id() != thread) ++wrongOrder;
    if (!f.encoder) encoderOnlyInRender = false;
    id e = (id) f.encoder;
    if (!pipeline || !e) return;
    cocoa::msg<void>(e, sel("setRenderPipelineState:"), (id) pipeline);
    if (context->depthPixelFormat()) cocoa::msg<void>(e, sel("setDepthStencilState:"), (id) depth);
    cocoa::msg<void>(e, sel("drawPrimitives:vertexStart:vertexCount:instanceCount:"), 3ul, 0ul, 6ul,
                     context->depthPixelFormat() ? 2ul : 1ul);
    if (!messUp) return;
    using SetScissor = void (*)(id, SEL, metaldetail::Scissor);
    reinterpret_cast<SetScissor>(objc_msgSend)(e, sel("setScissorRect:"), {0, 0, 1, 1});
    cocoa::msg<void>(e, sel("setCullMode:"), 1ul);
    cocoa::msg<void>(e, sel("setTriangleFillMode:"), 1ul);
  }
  void finishMetal(const MetalFrame& f) override {
    if (f.encoder) encoderOnlyInRender = false;
    ++frames;
    if (cocoa::msg<BOOL>((id) f.texture, sel("isFramebufferOnly"))) return; // not to be copied
    const int s = f.slot;
    // The GPU is through with this slot's last frame: that is the promise.
    if (buffers[s]) {
      std::lock_guard<std::mutex> hold(lock);
      picture.w = bufferW[s];
      picture.h = bufferH[s];
      picture.bytes.resize((size_t) picture.w * (size_t) picture.h * 4);
      std::memcpy(picture.bytes.data(), cocoa::msg<void*>(buffers[s], sel("contents")), picture.bytes.size());
    }
    const unsigned long row = (unsigned long) f.width * 4, size = row * (unsigned long) f.height;
    if (bufferW[s] != f.width || bufferH[s] != f.height) {
      metaldetail::letGo(buffers[s]);
      buffers[s] = cocoa::msg<id>((id) f.device, sel("newBufferWithLength:options:"), size, 0ul);
      bufferW[s] = f.width;
      bufferH[s] = f.height;
    }
    struct Three { unsigned long a, b, c; };
    id blit = cocoa::msg<id>((id) f.commandBuffer, sel("blitCommandEncoder"));
    cocoa::msg<void>(blit,
                     sel("copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toBuffer:destinationOffset:"
                         "destinationBytesPerRow:destinationBytesPerImage:"),
                     (id) f.texture, 0ul, 0ul, Three{0, 0, 0},
                     Three{(unsigned long) f.width, (unsigned long) f.height, 1}, buffers[s], 0ul, row, size);
    cocoa::msg<void>(blit, sel("endEncoding"));
  }
  void metalContextClosing() override {
    ++closed;
    if (std::this_thread::get_id() != thread) ++wrongOrder;
    MetalContext::release(pipeline);
    MetalContext::release(depth);
    for (id& b : buffers) metaldetail::letGo(b);
    pipeline = depth = nullptr;
  }
  Picture latest(MetalContext& c) {
    // As many frames on as it takes for one asked for now to come out.
    const uint64_t from = frames;
    waitUntil([&] {
      c.triggerRepaint();
      return frames >= from + 2 * MetalContext::kFramesInFlight;
    });
    std::lock_guard<std::mutex> hold(lock);
    return picture;
  }
};

/** What the window server has of a window of ours. By name: the SDK header
 *  marks it obsolete from macOS 15, where it still works for that. */
static Picture photograph(id view) {
  Picture p;
  using Take = void* (*)(cocoa::CGRect2, uint32_t, uint32_t, uint32_t);
  const Take take = (Take) dlsym(RTLD_DEFAULT, "CGWindowListCreateImage");
  const auto width = (size_t(*)(void*)) dlsym(RTLD_DEFAULT, "CGImageGetWidth");
  const auto height = (size_t(*)(void*)) dlsym(RTLD_DEFAULT, "CGImageGetHeight");
  const auto newContext = (void* (*) (void*, size_t, size_t, size_t, size_t, void*, uint32_t)) dlsym(
      RTLD_DEFAULT, "CGBitmapContextCreate");
  const auto draw = (void (*)(void*, cocoa::CGRect2, void*)) dlsym(RTLD_DEFAULT, "CGContextDrawImage");
  const auto space = (void* (*) ()) dlsym(RTLD_DEFAULT, "CGColorSpaceCreateDeviceRGB");
  const auto release = (void (*)(void*)) dlsym(RTLD_DEFAULT, "CFRelease");
  if (!take || !width || !height || !newContext || !draw || !space || !release) return p;
  const uint32_t number = (uint32_t) cocoa::msg<long>(cocoa::msg<id>(view, sel("window")), sel("windowNumber"));
  const double inf = INFINITY;
  void* image = take({{inf, inf}, {0, 0}}, 1u << 3, number, 1u); // this window, no frame
  if (!image) return p;
  p.w = (int) width(image);
  p.h = (int) height(image);
  p.bytes.resize((size_t) p.w * (size_t) p.h * 4);
  void* rgb = space();
  if (void* c = newContext(p.bytes.data(), (size_t) p.w, (size_t) p.h, 8, (size_t) p.w * 4, rgb, 2u | (2u << 12))) {
    draw(c, {{0, 0}, {(double) p.w, (double) p.h}}, image);
    release(c);
  }
  release(rgb);
  release(image);
  return p;
}

static long openDescriptors() {
  long n = 0;
  if (DIR* d = opendir("/dev/fd")) {
    while (readdir(d)) ++n;
    closedir(d);
  }
  return n;
}
static double megabytes() {
  task_vm_info_data_t info{};
  mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
  task_info(mach_task_self(), TASK_VM_INFO, (task_info_t) &info, &n);
  return (double) info.phys_footprint / 1048576.0;
}
static double msFor(const std::function<void()>& f) {
  const auto from = std::chrono::steady_clock::now();
  f();
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
}

static void metalTests() {
  cocoa::msg<id>(cocoa::cls("NSApplication"), sel("sharedApplication"));
  Component root, holder;
  Square view;
  root.setBounds(Box(0, 0, 200, 150));
  root.addChild(&holder);
  holder.setBounds(Box(0, 0, 200, 150));
  holder.addChild(&view);
  view.setBounds(Box(20, 30, 100, 80));

  id bare = makeHost();
  NativeWindowCocoa window;
  check(window.open((void*) bare, root, 200, 150), "an editor window, off every screen");
  id parent = (id) window.handle();

  Drawer drawer;
  MetalContext metal;
  metal.setRenderer(&drawer);
  metal.setTextureReadable(true);
  if (!metal.attachTo(view, (void*) parent)) {
    std::printf("  SKIPPED -- %s\n", metal.lastError().c_str());
    return;
  }
  std::printf("  device: %s\n", metal.deviceName().c_str());
  id surface = (id) metal.nativeSurfaceHandle();
  const float s = metaldetail::surfaceOfView(surface)->scale();
  const auto px = [s](double v) { return (int) std::lround(v * s); };
  check(waitUntil([&] { return drawer.frames > 0; }), "a first frame is drawn");
  check(drawer.created == 1 && drawer.thread != drawer.main, "the renderer is created once, on a thread of its own");
  check(drawer.compileError.empty(), "a library compiles");
  check(drawer.badRefused && drawer.badError.find("error") != std::string::npos,
        "one that does not is refused with the compiler's words");

  Picture p = drawer.latest(metal);
  check(p.w == px(100) && p.h == px(80), "the picture has the component's size in device pixels");
  check(p.at(px(30), px(20)).is(255, 0, 0), "what is drawn at the top left is at the top left");
  check(p.at(px(80), px(60)).is(0, 0, 0) && p.at(px(80), px(20)).is(0, 0, 0) && p.at(px(30), px(60)).is(0, 0, 0),
        "...and the rest is the clear colour");
  check(p.at(px(5), px(5)).is(255, 255, 255), "the component's painting is over it");
  check(p.at(px(15), px(5)).is(127, 0, 128), "...a half transparent part blended once, not twice");
  check(drawer.encoderOnlyInRender && drawer.prepared > 0, "each callback gets what it is documented to");
  metal.setClearColour(Colour{10, 200, 30, 0});
  check(drawer.latest(metal).at(px(80), px(60)).is(10, 200, 30), "a clear colour set while drawing");
  metal.setClearColour(Colour{0, 0, 0, 255});
  drawer.messUp = true;
  check(drawer.latest(metal).at(px(5), px(5)).is(255, 255, 255),
        "a renderer that leaves its scissor, cull and fill state set does not spoil the painting");
  drawer.messUp = false;
  view.filled = false;
  view.repaint();
  check(waitUntil([&] { return drawer.latest(metal).at(px(5), px(5)).is(255, 0, 0); }), "a change to the painting arrives");
  view.filled = true;
  metal.setComponentPaintingEnabled(false);
  check(drawer.latest(metal).at(px(5), px(5)).is(255, 0, 0), "painting switched off stays off");
  metal.setComponentPaintingEnabled(true);

  pump(150);
  uint64_t before = metal.frameCount();
  pump(200);
  check(metal.frameCount() == before, "nothing is drawn while nothing asks");
  metal.triggerRepaint();
  check(waitUntil([&] { return metal.frameCount() > before; }), "triggerRepaint draws a frame");
  metal.setContinuousRepainting(true);
  before = metal.frameCount();
  pump(500);
  std::printf("       (%d frames in 500 ms, vsync)\n", (int) (metal.frameCount() - before));
  check(metal.frameCount() >= before + 10, "continuous repainting keeps drawing");
  metal.setVsyncEnabled(false);
  pump(100);
  before = metal.frameCount();
  pump(500);
  std::printf("       (%d frames in 500 ms, no vsync)\n", (int) (metal.frameCount() - before));
  check(metal.frameCount() >= before + 10 && metal.frameCount() <= before + 130,
        "...and without vsync, at most every 4 ms");
  metal.setVsyncEnabled(true);

  // The way up on the screen, which the drawable cannot tell.
  pump(200);
  const Picture shot = photograph(parent);
  if (shot.w == 0) {
    std::printf("       (the window server gave no picture)\n");
  } else {
    const double z = shot.w / 200.0;
    const auto on = [&](double x, double y) { return shot.at((int) (x * z), (int) (y * z)); };
    const Pixel topLeft = on(50, 50), bottomLeft = on(50, 90), overlay = on(25, 35);
    std::printf("       (window %dx%d: top left %d %d %d, bottom left %d %d %d, painting %d %d %d)\n", shot.w, shot.h,
                topLeft.r, topLeft.g, topLeft.b, bottomLeft.r, bottomLeft.g, bottomLeft.b, overlay.r, overlay.g,
                overlay.b);
    check(topLeft.r > 200 && topLeft.g < 90 && bottomLeft.r < 40, "in the window it is the right way up");
    check(overlay.r > 230 && overlay.g > 230 && overlay.b > 230, "...with the painting where the component is");
  }

  // Following the component.
  id clip = cocoa::msg<id>(surface, sel("superview"));
  const auto isAt = [](const cocoa::CGRect2& r, double x, double y, double w, double h) {
    return r.origin.x == x && r.origin.y == y && r.size.width == w && r.size.height == h;
  };
  check(cocoa::msg<id>(clip, sel("superview")) == parent && isAt(rectOf(clip, "frame"), 20, 30, 100, 80),
        "the surface is in the editor's view, over the component");
  using HitTest = id (*)(id, SEL, cocoa::CGPoint2);
  check(reinterpret_cast<HitTest>(objc_msgSend)(clip, sel("hitTest:"), {50, 50}) == nullptr,
        "clicks go through to the component tree");
  view.setBounds(Box(40, 10, 60, 50));
  check(waitUntil([&] { return isAt(rectOf(clip, "frame"), 40, 10, 60, 50); }), "it moves and resizes with it");
  p = drawer.latest(metal);
  check(p.w == px(60) && p.h == px(50) && p.at(px(20), px(20)).is(255, 0, 0), "...and the picture too");
  view.setBounds(Box(170, -20, 60, 50));
  check(waitUntil([&] { return isAt(rectOf(clip, "frame"), 170, 0, 30, 30); }) &&
            isAt(rectOf(surface, "frame"), 0, -20, 60, 50),
        "half outside its parent, only the part inside shows");
  view.setBounds(Box(20, 30, 100, 80));
  holder.setVisible(false);
  check(waitUntil([&] { return cocoa::msg<BOOL>(surface, sel("isHidden")) == YES; }), "hidden with its parent");
  pump(100);
  before = metal.frameCount();
  pump(200);
  check(metal.frameCount() == before, "...nothing is drawn, though it repaints continuously");
  holder.setVisible(true);
  check(waitUntil([&] { return metal.frameCount() > before; }), "shown again, it draws again");

  const double closing = msFor([&] { metal.detach(); });
  std::printf("       (detach took %.0f ms)\n", closing);
  check(drawer.closed == 1 && drawer.wrongOrder == 0, "detach closes the renderer once, on its thread");
  check(!metal.isAttached() && metal.nativeSurfaceHandle() == nullptr &&
            cocoa::msg<unsigned long>(cocoa::msg<id>(parent, sel("subviews")), sel("count")) == 0,
        "...and the view is gone");
  metal.detach();
  check(drawer.closed == 1, "a second detach does nothing");

  for (int samples : {1, 4, 64}) {
    Drawer d;
    MetalContext c;
    c.setRenderer(&d);
    c.setTextureReadable(true);
    c.setDepthBufferEnabled(true);
    c.setSampleCount(samples);
    const bool attached = c.attachTo(view, (void*) parent);
    p = attached ? d.latest(c) : Picture();
    std::printf("       (%d samples asked for, %d given)\n", samples, c.sampleCount());
    check(attached && (samples == 1 ? c.sampleCount() == 1 : c.sampleCount() >= 2), "attached with a depth buffer");
    check(p.at(px(30), px(20)).is(255, 0, 0) && p.at(px(80), px(60)).is(0, 255, 0),
          "...what is nearer stays in front of what is drawn later");
    check(p.at(px(5), px(5)).is(255, 255, 255), "...and the painting over both");
  }

  {
    MetalContext plain;
    plain.setClearColour(Colour{200, 0, 0, 255});
    check(plain.attachTo(view, (void*) parent) && waitUntil([&] { return plain.frameCount() > 0; }),
          "without a renderer it still shows");
    Bitmap b(3, 2);
    void* texture = plain.newTexture(b);
    check(texture && cocoa::msg<unsigned long>((id) texture, sel("width")) == 3 && !plain.newTexture(Bitmap()),
          "a texture from a Bitmap, and none from an empty one");
    MetalContext::release(texture);
    MetalContext::release(nullptr);
    check(!plain.attachTo(view, nullptr) && !plain.lastError().empty() && !plain.isAttached(),
          "with no window to be in, it says so");
  }

  // The host closes the editor's window under a running thread.
  {
    id host;
    Drawer d;
    MetalContext c;
    c.setRenderer(&d);
    c.setContinuousRepainting(true);
    double took = 0;
    {
      const metaldetail::Pool pool;
      host = makeHost();
      check(c.attachTo(view, (void*) host), "attached to a view of the host's");
    }
    waitUntil([&] { return c.frameCount() > 3; });
    {
      const metaldetail::Pool pool;
      took = msFor([&] {
        closeHost(host);
      });
    }
    pump(30);
    check(d.closed == 1 && d.wrongOrder == 0, "the host closing its window closes the renderer, on its thread");
    std::printf("       (closing took %.0f ms)\n", took);
    before = c.frameCount();
    pump(100);
    check(!c.isAttached() && c.frameCount() == before, "...and nothing is drawn after");
    c.detach();
    check(d.closed == 1, "a detach afterwards closes nothing twice");
  }

  // Open and close, every fourth with the host going first.
  int bad = 0;
  double early = 0;
  long fds = 0;
  for (int i = 0; i < 120; ++i) {
    const metaldetail::Pool pool;
    const bool hostFirst = i % 4 == 3;
    id host = hostFirst ? makeHost() : parent;
    Drawer d;
    {
      MetalContext c;
      c.setRenderer(&d);
      c.setSampleCount(i % 2 ? 4 : 1);
      c.setContinuousRepainting(true);
      if (!c.attachTo(view, (void*) host) || !waitUntil([&] { return c.frameCount() > 0; })) ++bad;
      if (hostFirst) closeHost(host);
    }
    if (d.created != 1 || d.closed != 1 || d.wrongOrder) ++bad;
    if (i == 39) {
      early = megabytes();
      fds = openDescriptors();
    }
  }
  check(bad == 0, "120 times open and closed, each created and closed once, in order");
  std::printf("       (memory %+.1f MB, descriptors %+ld over the last 80)\n", megabytes() - early,
              openDescriptors() - fds);
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
  early = megabytes(); // which keeps what is freed
#endif
#endif
  check(megabytes() - early < 40.0 && openDescriptors() <= fds + 2, "...with nothing left behind");
  window.close();
}
#endif

int main() {
  std::printf("── Metal ──\n");
#if defined(SONORE_METAL)
  if (!MetalContext::unavailableReason().empty())
    std::printf("  SKIPPED -- %s\n", MetalContext::unavailableReason().c_str());
  else
    metalTests();
#else
  Square view;
  view.setBounds(Box(0, 0, 10, 10));
  MetalContext metal;
  int somewhere = 0;
  check(!metal.attachTo(view, &somewhere) && metal.lastError() == MetalContext::unavailableReason() &&
            !metal.lastError().empty(),
        "attachTo says there is no Metal here");
  std::string why;
  check(!metal.newLibrary("x", &why) && !why.empty() && !metal.newTexture(Bitmap(2, 2)), "...and nothing can be made");
  metal.setContinuousRepainting(true);
  metal.triggerRepaint();
  metal.detach();
  check(!metal.isAttached() && metal.frameCount() == 0, "every call is harmless");
#endif
  std::printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
