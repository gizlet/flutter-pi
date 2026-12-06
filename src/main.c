
#define _GNU_SOURCE

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "gizlet_perf.h"

int flutterpi_app_main(int argc, char **argv);
int crashpad_handler_main(int argc, char **argv);

#ifdef HAVE_BUNDLED_CRASHPAD_HANDLER
static bool running_in_crashpad_mode(int argc, char **argv) {
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--attachment=FlutterpiCrashpadHandlerMode") == 0) {
            return true;
        }
    }

    return false;
}
#endif

int main(int argc, char **argv) {
#ifdef HAVE_BUNDLED_CRASHPAD_HANDLER
    if (running_in_crashpad_mode(argc, argv)) {
        return crashpad_handler_main(argc, argv);
    }
#endif

    gizlet_perf_init_from_env();

    const char *bundle = getenv("GIZLET_APP_DIR");
    if (argc == 1 && bundle != NULL && bundle[0] != '\0') {
        const char *language = getenv("GIZLET_LANG");
        if (language != NULL && strcmp(language, "zh-CN") == 0) {
            setenv("LANG", "zh_CN.UTF-8", 1);
        } else {
            setenv("LANG", "en_US.UTF-8", 1);
        }
        char *args[] = { argv[0], "--release", (char *) bundle, NULL };
        return flutterpi_app_main(3, args);
    }

    return flutterpi_app_main(argc, argv);
}
