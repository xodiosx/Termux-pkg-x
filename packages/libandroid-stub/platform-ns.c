#include "platform-ns.h"

#include <android/dlext.h>
#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* The same directories ld.config.txt gives the default namespace of a binary
 * below /data; everything else comes in over a namespace link. */
#ifdef __LP64__
#define LIBRARY_PATH "/system/lib64:/system/system_ext/lib64"
#else
#define LIBRARY_PATH "/system/lib:/system/system_ext/lib"
#endif

/* Core bionic libraries that must be imported so the new namespace never
 * loads a second libc.  ld-android.so and libdl_android.so are linked
 * separately below so that a failure on those (which are private to the
 * linker) does not tear down the whole namespace. */
#define CORE_IMPORTED_LIBRARIES "libc.so:libm.so:libdl.so:liblog.so"

/* Names that the Android 10 linker may or may not expose to a user-space
 * namespace.  Linked individually, best-effort. */
#define LINKER_IMPORTED_LIBRARIES "ld-android.so"
#define DL_ANDROID_LIBRARY        "libdl_android.so"

/* As defined in bionic's <android/dlext_namespaces.h>, which the NDK does not
 * ship. */
enum {
    ANDROID_NAMESPACE_TYPE_REGULAR = 0,
    ANDROID_NAMESPACE_TYPE_ISOLATED = 1,
    ANDROID_NAMESPACE_TYPE_SHARED = 2,
};

/* Platform namespaces are named in the linker configuration; which of them
 * exist differs between Android versions, and vendors add their own. */
static const char *const linker_configs[] = {
    "/linkerconfig/ld.config.txt", /* generated at boot since Android 11 */
    "/system/etc/ld.config.txt",
};

static struct android_namespace_t *(*create_namespace)(
        const char *name, const char *ld_library_path, const char *default_library_path,
        uint64_t type, const char *permitted_when_isolated_path,
        struct android_namespace_t *parent, const void *caller_addr);

static bool (*link_namespaces)(struct android_namespace_t *from,
        struct android_namespace_t *to, const char *shared_libs_sonames);

static bool (*link_all_libs)(struct android_namespace_t *from, struct android_namespace_t *to);

static struct android_namespace_t *(*get_exported_namespace)(const char *name);

/* Links every platform namespace the linker exposes to this process. */
static void link_platform_namespaces(struct android_namespace_t *ns) {
    struct android_namespace_t *seen[64];
    unsigned n_seen = 0, i;
    char line[512];
    FILE *f = NULL;

    for (i = 0; !f && i < sizeof(linker_configs) / sizeof(*linker_configs); i++)
        f = fopen(linker_configs[i], "r");

    if (!f)
        return;

    /* Never link the namespace we came from. */
    if ((seen[0] = get_exported_namespace("default")))
        n_seen = 1;

    while (fgets(line, sizeof(line), f)) {
        struct android_namespace_t *platform;
        char name[128];
        const char *end;
        size_t length;

        if (strncmp(line, "namespace.", 10) != 0)
            continue;
        if (!(end = strchr(line + 10, '.')))
            continue;
        if (strncmp(end, ".visible = true", 15) != 0)
            continue;

        length = end - line - 10;
        if (length >= sizeof(name))
            continue;

        memcpy(name, line + 10, length);
        name[length] = '\0';

        if (!(platform = get_exported_namespace(name)))
            continue;

        for (i = 0; i < n_seen; i++)
            if (seen[i] == platform)
                platform = NULL;

        if (platform && n_seen < sizeof(seen) / sizeof(*seen)) {
            seen[n_seen++] = platform;
            link_all_libs(ns, platform);
        }
    }

    fclose(f);
}

/* Returns the namespace the platform libraries are loaded into, or NULL if the
 * linker does not let us have one. Created on first use and shared from then
 * on. */
static struct android_namespace_t *platform_namespace(void) {
    static struct android_namespace_t *ns;
    static bool created;

    void *linker;

    if (created)
        return ns;

    created = true;

    if (!(linker = dlopen("libdl.so", RTLD_NOW)))
        return NULL;

    create_namespace = (__typeof__(create_namespace)) dlsym(linker, "__loader_android_create_namespace");
    link_namespaces = (__typeof__(link_namespaces)) dlsym(linker, "__loader_android_link_namespaces");
    link_all_libs = (__typeof__(link_all_libs)) dlsym(linker, "__loader_android_link_namespaces_all_libs");
    get_exported_namespace = (__typeof__(get_exported_namespace)) dlsym(linker, "__loader_android_get_exported_namespace");

    /* These entry points are implemented in the linker itself, which is never
     * unloaded, so the handle is of no further use. */
    dlclose(linker);

    if (!create_namespace || !link_namespaces || !link_all_libs || !get_exported_namespace) {
        fprintf(stderr, "[platform-ns] one or more __loader_* symbols missing\n");
        return NULL;
    }

    ns = create_namespace("termux-platform", LIBRARY_PATH, LIBRARY_PATH,
                          ANDROID_NAMESPACE_TYPE_REGULAR, NULL, NULL,
                          (const void *) &platform_namespace);
    if (!ns) {
        fprintf(stderr, "[platform-ns] create_namespace failed\n");
        return NULL;
    }

    /* Core bionic import is mandatory: without it a second libc would be
     * loaded into the new namespace.  A NULL target means the default
     * namespace, i.e. ours. */
    if (!link_namespaces(ns, NULL, CORE_IMPORTED_LIBRARIES)) {
        fprintf(stderr, "[platform-ns] link_namespaces(core) failed\n");
        ns = NULL;
        return NULL;
    }

    /* Make sure libdl_android.so is present in the default namespace before
     * we ask the linker to fall back to it from our namespace. */
    void *dl_android = dlopen(DL_ANDROID_LIBRARY, RTLD_NOW | RTLD_GLOBAL);

    /* Best-effort imports.  Neither is required for the namespace to stay
     * valid; if the Android 10 linker refuses them, we simply end up with a
     * namespace that cannot route android_load_sphal_library() calls through
     * the in-memory linker, and callers should fall back to plain dlopen for
     * EGL/GPU-related libraries. */
    bool linked_ld          = link_namespaces(ns, NULL, LINKER_IMPORTED_LIBRARIES);
    bool linked_dl_android  = dl_android && link_namespaces(ns, NULL, DL_ANDROID_LIBRARY);

    fprintf(stderr,
            "[platform-ns] ns=%p dl_android=%p linked_ld=%d linked_dl_android=%d\n",
            (void *) ns, dl_android, linked_ld, linked_dl_android);

    /* Do not dlclose(dl_android): RTLD_GLOBAL keeps it alive in the default
     * namespace so the linker can find it on future fallbacks. */

    link_platform_namespaces(ns);

    return ns;
}

void *platform_dlopen(const char *path, int flags) {
    struct android_namespace_t *ns = platform_namespace();
    void *handle = NULL;

    if (ns) {
        android_dlextinfo info = {
            .flags = ANDROID_DLEXT_USE_NAMESPACE,
            .library_namespace = ns,
        };

        handle = android_dlopen_ext(path, flags, &info);
    }

    /* Whatever went wrong, without a namespace of our own the behaviour is
     * still the one the wrappers had before. */
    if (!handle)
        handle = dlopen(path, flags);

    return handle;
}
