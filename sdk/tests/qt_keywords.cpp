// SPDX-License-Identifier: Apache-2.0
// Nothing here is run: building is the test. Qt's headers define these five
// words as macros (qtmetamacros.h, without QT_NO_KEYWORDS), so a plugin or an
// application that includes one of them before the SDK's compiles no header that
// uses such a word as a name. A lambda called emit in the text shaper stopped
// nearly every gfx header, and with it every plugin. Here every public header is
// read after them, a plugin in every format this file is given among them.
//
// every_header.h is a file of #include lines that CMakeLists.txt writes from the
// include folder, so a new header is in it.
#define signals public
#define slots
#define emit
#define foreach(variable, container) for (variable : container)
#define forever for (;;)

#include "../examples/trim/plugin.cpp"

#include "every_header.h"
