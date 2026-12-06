// Loads the built backend with dlopen() and checks that it exports the full
// SANE entry point set and that init/get_devices/exit run cleanly.
//
// Copyright 2026 the KonicMinolta1590MF contributors
// GPL-2.0-or-later

#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

#include "sane/sane.h"

typedef SANE_Status (*init_fn)(SANE_Int *, SANE_Auth_Callback);
typedef void (*exit_fn)(void);
typedef SANE_Status (*get_devices_fn)(const SANE_Device ***, SANE_Bool);
typedef SANE_Status (*open_fn)(SANE_String_Const, SANE_Handle *);
typedef void (*close_fn)(SANE_Handle);
typedef const SANE_Option_Descriptor *(*get_option_descriptor_fn)(SANE_Handle, SANE_Int);
typedef SANE_Status (*control_option_fn)(SANE_Handle, SANE_Int, SANE_Action, void *, SANE_Int *);
typedef SANE_Status (*get_parameters_fn)(SANE_Handle, SANE_Parameters *);
typedef SANE_Status (*start_fn)(SANE_Handle);
typedef SANE_Status (*read_fn)(SANE_Handle, SANE_Byte *, SANE_Int, SANE_Int *);
typedef void (*cancel_fn)(SANE_Handle);
typedef SANE_Status (*set_io_mode_fn)(SANE_Handle, SANE_Bool);
typedef SANE_Status (*get_select_fd_fn)(SANE_Handle, SANE_Int *);

static void *must_sym(void *h, const char *name) {
    void *p = dlsym(h, name);
    if (!p) {
        fprintf(stderr, "missing symbol %s: %s\n", name, dlerror());
    }
    return p;
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: %s <path-to-libsane-km1590mf.so>\n", argv[0]);
        return 1;
    }

    void *h = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        fprintf(stderr, "dlopen failed: %s\n", dlerror());
        return 1;
    }

    const char *names[] = {
        "sane_km1590mf_init",
        "sane_km1590mf_exit",
        "sane_km1590mf_get_devices",
        "sane_km1590mf_open",
        "sane_km1590mf_close",
        "sane_km1590mf_get_option_descriptor",
        "sane_km1590mf_control_option",
        "sane_km1590mf_get_parameters",
        "sane_km1590mf_start",
        "sane_km1590mf_read",
        "sane_km1590mf_cancel",
        "sane_km1590mf_set_io_mode",
        "sane_km1590mf_get_select_fd",
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        if (!must_sym(h, names[i])) {
            return 1;
        }
    }

    init_fn init = (init_fn)must_sym(h, "sane_km1590mf_init");
    exit_fn exit_fn_ = (exit_fn)must_sym(h, "sane_km1590mf_exit");
    get_devices_fn get_devices = (get_devices_fn)must_sym(h, "sane_km1590mf_get_devices");

    SANE_Int version = 0;
    SANE_Status st = init(&version, NULL);
    if (st != SANE_STATUS_GOOD) {
        fprintf(stderr, "init returned %d\n", st);
        return 1;
    }
    if (SANE_VERSION_MAJOR(version) != SANE_CURRENT_MAJOR) {
        fprintf(stderr, "bad version code 0x%x\n", version);
        return 1;
    }

    const SANE_Device **list = NULL;
    st = get_devices(&list, SANE_FALSE);
    if (st != SANE_STATUS_GOOD) {
        fprintf(stderr, "get_devices returned %d\n", st);
        return 1;
    }

    int count = 0;
    if (list) {
        while (list[count]) {
            printf("  device: %s (%s %s)\n", list[count]->name,
                   list[count]->vendor, list[count]->model);
            ++count;
        }
    }

    exit_fn_();
    dlclose(h);
    printf("BACKEND ABI OK (%d device(s) present)\n", count);
    return 0;
}
