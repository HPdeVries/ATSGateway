#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Log the running slot/state and confirm a pending image only after the
 * caller's required initialization has succeeded. An unhealthy pending image
 * is rejected and rolled back immediately. */
bool ats_ota_confirm_boot(bool healthy);

const char *ats_ota_running_version(void);

#ifdef __cplusplus
}
#endif
