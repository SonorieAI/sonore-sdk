// SPDX-License-Identifier: Apache-2.0
// Sonore SDK test fixture: a plugin whose page is a folder (sonore_add_ui),
// built twice under two names. web_editor_x11_test opens both in one host.
#define SONORE_NUM_PARAMS 2

#include <sonore/dsp.h>

struct SonoreDsp {
  void prepare(const sonore::ProcessSpec&) {}
  void process(sonore::AudioBlock<float>&, const float*) {}
};

#include <sonore/plugin.h>

static const sonore::ParamInfo kParamTable[SONORE_NUM_PARAMS] = {
    {"proof", "Proof", "", 0.0f, 1.0f, 0.0f, 0},
    {"visits", "Visits", "", 0.0f, 1000.0f, 0.0f, 1001},
};

#if defined(SONORE_TEST_SECOND)
#define SONORE_TEST_ID "com.sonorie.test.web-folder-two"
#define SONORE_TEST_NAME "Web Folder Two"
#else
#define SONORE_TEST_ID "com.sonorie.test.web-folder-one"
#define SONORE_TEST_NAME "Web Folder One"
#endif

static const sonore::PluginDescriptor kDesc = {
    SONORE_TEST_ID, SONORE_TEST_NAME, "Sonorie", "1.0.0", "A page served from a folder.", "https://sonorie.com",
    false, kParamTable, SONORE_NUM_PARAMS, nullptr, 0, "utility",
};

#include <sonore/formats.h>
