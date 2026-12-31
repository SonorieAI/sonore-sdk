// SPDX-License-Identifier: Apache-2.0
// Sonore SDK: one plugin's OpenGL surface, in a module of its own.
//
// opengl_test loads two of these, as a host with two OpenGL plugins open has
// them: each with its own copy of the X error handler, and unloaded by itself.
#include <sonore/gfx/opengl.h>

#include <memory>
#include <string>

static std::unique_ptr<sonore::gfx::gldetail::NativeSurface> g_surface;

extern "C" __attribute__((visibility("default"))) bool gl_module_open(void* parent) {
  g_surface.reset(new sonore::gfx::gldetail::NativeSurface());
  std::string error;
  return g_surface->create(parent, sonore::gfx::gldetail::SurfaceRequest(), error);
}

extern "C" __attribute__((visibility("default"))) void gl_module_close() { g_surface.reset(); }
