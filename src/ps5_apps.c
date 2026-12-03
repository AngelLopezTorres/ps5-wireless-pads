#include "ps5_apps.h"
#include "launcher.h"
#include "log.h"

#include <dlfcn.h>
#include <stddef.h>
#include <sys/stat.h>

extern const unsigned char icon_png_data[];
extern const unsigned int icon_png_data_len;

typedef int (*appinst_init_fn)(void);
typedef int (*appinst_term_fn)(void);
typedef int (*appinst_install_dir_fn)(const char *title_id, const char *dir, void *reserved);
typedef int (*appinst_uninstall_fn)(const char *title_id);

static appinst_init_fn        g_init;
static appinst_term_fn        g_term;
static appinst_install_dir_fn g_install_dir;
static appinst_uninstall_fn   g_uninstall;
static int                    g_loaded;

/* Resolve libSceAppInstUtil at run time rather than linking it: newer firmwares
 * (e.g. 13.60) do not export sceAppInstUtilAppInstallTitleDir, and a static
 * import would abort the payload in crt1 before main() ever runs. */
static int load_appinst(void)
{
    static const char *const paths[] = {
        "/system/priv/lib/libSceAppInstUtil.sprx",
        "/system/common/lib/libSceAppInstUtil.sprx",
        "libSceAppInstUtil.sprx",
    };
    void *lib = NULL;
    size_t i;

    if (g_loaded) return g_init && g_term;
    g_loaded = 1;
    for (i = 0; i < sizeof paths / sizeof paths[0] && !lib; i++)
        lib = dlopen(paths[i], RTLD_NOW);
    if (!lib) {
        log_line("launcher: libSceAppInstUtil not available, skipping media-row icon");
        return 0;
    }
    g_init        = (appinst_init_fn)dlsym(lib, "sceAppInstUtilInitialize");
    g_term        = (appinst_term_fn)dlsym(lib, "sceAppInstUtilTerminate");
    g_install_dir = (appinst_install_dir_fn)dlsym(lib, "sceAppInstUtilAppInstallTitleDir");
    g_uninstall   = (appinst_uninstall_fn)dlsym(lib, "sceAppInstUtilAppUnInstall");
    return g_init && g_term;
}

int apps_install_launcher(void)
{
    struct stat st;
    int w, r;

    if (!load_appinst() || !g_install_dir) {
        log_line("launcher: sceAppInstUtilAppInstallTitleDir unavailable on this firmware, skipping");
        return -1;
    }
    w = launcher_write(LAUNCHER_APP_ROOT, icon_png_data, icon_png_data_len);
    if (w < 0) {
        log_line("launcher: could not write the files under %s", LAUNCHER_APP_ROOT);
        return -1;
    }
    if (w == 0 && stat(LAUNCHER_APP_ROOT "/" LAUNCHER_TITLE_ID "/sce_sys/icon0.png", &st) == 0) {
        log_line("launcher: already installed and up to date");
        return 0;
    }
    if ((r = g_init()) != 0) {
        log_line("launcher: sceAppInstUtilInitialize -> %#x", (unsigned)r);
        return -1;
    }
    r = g_install_dir(LAUNCHER_TITLE_ID, LAUNCHER_APP_ROOT "/", 0);
    g_term();
    log_line("launcher: installed %s in the media row -> %#x", LAUNCHER_TITLE_ID, (unsigned)r);
    return r == 0 ? 0 : -1;
}

int apps_remove_launcher(void)
{
    int r;

    if (!load_appinst() || !g_uninstall) {
        log_line("launcher: sceAppInstUtilAppUnInstall unavailable on this firmware");
        launcher_remove_files(LAUNCHER_APP_ROOT);
        return -1;
    }
    r = g_init();
    if (r == 0) {
        r = g_uninstall(LAUNCHER_TITLE_ID);
        g_term();
    }
    log_line("launcher: removed %s -> %#x", LAUNCHER_TITLE_ID, (unsigned)r);
    launcher_remove_files(LAUNCHER_APP_ROOT);
    return r == 0 ? 0 : -1;
}
