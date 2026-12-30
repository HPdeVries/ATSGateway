#include "gw_firmware_image.h"

#include <string.h>

#define IMAGE_MAGIC        0xE9U
#define APP_DESC_OFFSET    32U
#define APP_DESC_MAGIC     0xABCD5432UL
#define VERSION_OFFSET     (APP_DESC_OFFSET + 16U)
#define PROJECT_OFFSET     (APP_DESC_OFFSET + 48U)
#define FIELD_SIZE         32U

bool gw_firmware_image_check(const uint8_t *image, size_t length,
                             const char *project,
                             char *version, size_t version_capacity)
{
    if (image == NULL || project == NULL || length < GW_FIRMWARE_IMAGE_PREFIX
        || image[0] != IMAGE_MAGIC) {
        return false;
    }
    const uint32_t magic = (uint32_t)image[APP_DESC_OFFSET]
        | (uint32_t)image[APP_DESC_OFFSET + 1U] << 8
        | (uint32_t)image[APP_DESC_OFFSET + 2U] << 16
        | (uint32_t)image[APP_DESC_OFFSET + 3U] << 24;
    if (magic != APP_DESC_MAGIC) {
        return false;
    }
    const char *name = (const char *)&image[PROJECT_OFFSET];
    const size_t name_length = strnlen(name, FIELD_SIZE);
    if (name_length == FIELD_SIZE || strcmp(name, project) != 0) {
        return false;
    }
    if (version != NULL && version_capacity > 0U) {
        const char *source = (const char *)&image[VERSION_OFFSET];
        size_t n = strnlen(source, FIELD_SIZE);
        if (n >= version_capacity) {
            n = version_capacity - 1U;
        }
        memcpy(version, source, n);
        version[n] = '\0';
    }
    return true;
}
