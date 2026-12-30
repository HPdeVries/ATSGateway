#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Bytes of an app image needed to read its application description: the
 * image header (24), the first segment header (8) and esp_app_desc_t up to
 * and including project_name. */
#define GW_FIRMWARE_IMAGE_PREFIX 112U

/* True when `image` starts with an ESP app image whose description names
 * `project` (e.g. "ats_gateway"), so a panel image is refused before any
 * flash is written. The signature is checked later by esp_ota_end(). On
 * success copies the image version (NUL-terminated) into `version`. */
bool gw_firmware_image_check(const uint8_t *image, size_t length,
                             const char *project,
                             char *version, size_t version_capacity);
