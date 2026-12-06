// Public SANE entry points exported by libsane-km1590mf.
//
// The SANE dll loader resolves these by name (sane_<backend>_<op>).
//
// Copyright 2026 the KonicMinolta1590MF contributors
// GPL-2.0-or-later

#ifndef KM1590MF_SANE_H
#define KM1590MF_SANE_H

#include "sane/sane.h"

#ifdef __cplusplus
extern "C" {
#endif

SANE_Status sane_km1590mf_init(SANE_Int *version_code,
                               SANE_Auth_Callback authorize);
void sane_km1590mf_exit(void);
SANE_Status sane_km1590mf_get_devices(const SANE_Device ***device_list,
                                      SANE_Bool local_only);
SANE_Status sane_km1590mf_open(SANE_String_Const devicename,
                               SANE_Handle *handle);
void sane_km1590mf_close(SANE_Handle handle);
const SANE_Option_Descriptor *
sane_km1590mf_get_option_descriptor(SANE_Handle handle, SANE_Int option);
SANE_Status sane_km1590mf_control_option(SANE_Handle handle, SANE_Int option,
                                         SANE_Action action, void *value,
                                         SANE_Int *info);
SANE_Status sane_km1590mf_get_parameters(SANE_Handle handle,
                                         SANE_Parameters *params);
SANE_Status sane_km1590mf_start(SANE_Handle handle);
SANE_Status sane_km1590mf_read(SANE_Handle handle, SANE_Byte *data,
                               SANE_Int max_length, SANE_Int *length);
void sane_km1590mf_cancel(SANE_Handle handle);
SANE_Status sane_km1590mf_set_io_mode(SANE_Handle handle,
                                      SANE_Bool non_blocking);
SANE_Status sane_km1590mf_get_select_fd(SANE_Handle handle, SANE_Int *fd);

#ifdef __cplusplus
}
#endif

#endif /* KM1590MF_SANE_H */
