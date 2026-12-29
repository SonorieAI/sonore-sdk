// SPDX-License-Identifier: Apache-2.0
// See ../jni.h. The density is always the one the activity started with, as
// Android 15's is: what a changed one shows is that nobody goes by this.
#pragma once
#include <android/native_activity.h>
enum { ACONFIGURATION_DENSITY_ANY = 0xfffe, ACONFIGURATION_DENSITY_NONE = 0xffff };
struct AConfiguration {};
inline AConfiguration* AConfiguration_new() { return new AConfiguration(); }
inline void AConfiguration_delete(AConfiguration* c) { delete c; }
inline void AConfiguration_fromAssetManager(AConfiguration*, AAssetManager*) {}
inline int32_t AConfiguration_getDensity(AConfiguration*) { return 420; }
