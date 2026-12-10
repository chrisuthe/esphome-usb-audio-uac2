// Loads a saved descriptor through the driver copy and returns its AudioStreaming interfaces, for test_choice.
#pragma once

#include "usb/uac_host.h"

#ifdef __cplusplus
extern "C" {
#endif

struct desc_iface {
    uac_host_dev_info_t info;
    uac_host_dev_alt_param_t alts[32];  // alts[0] is setting 1
};

// Returns the number of interfaces stored in out (at most max), or -1 when the file or device is rejected.
int load_descriptor(const char *path, int high_speed, struct desc_iface *out, int max);

#ifdef __cplusplus
}
#endif
