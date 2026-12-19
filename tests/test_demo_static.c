/* Static copy of the demo plugin for the static-mode test: the same source
   the host links with --plugins-static, compiled into the test binary with the
   export macro inert. */
#define PLUGIN_STATIC 1
#include "../plugins/demo/demo.c"
