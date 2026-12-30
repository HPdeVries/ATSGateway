#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "gw_firmware_image.h"

static void make_image(uint8_t *image, const char *project, const char *version)
{
    memset(image, 0, GW_FIRMWARE_IMAGE_PREFIX);
    image[0] = 0xE9;
    image[32] = 0x32; image[33] = 0x54; image[34] = 0xCD; image[35] = 0xAB;
    memcpy(&image[48], version, strlen(version));
    memcpy(&image[80], project, strlen(project));
}

int main(void)
{
    uint8_t image[GW_FIRMWARE_IMAGE_PREFIX];
    char version[33];

    make_image(image, "ats_gateway", "0.13.0");
    assert(gw_firmware_image_check(image, sizeof(image), "ats_gateway",
                                   version, sizeof(version)));
    assert(strcmp(version, "0.13.0") == 0);

    char small[4];
    assert(gw_firmware_image_check(image, sizeof(image), "ats_gateway",
                                   small, sizeof(small)));
    assert(strcmp(small, "0.1") == 0);

    /* A panel image is refused. */
    make_image(image, "ats_touch", "0.13.0");
    assert(!gw_firmware_image_check(image, sizeof(image), "ats_gateway",
                                    NULL, 0));
    /* A prefix of the right name is refused. */
    make_image(image, "ats_gateway2", "1");
    assert(!gw_firmware_image_check(image, sizeof(image), "ats_gateway",
                                    NULL, 0));

    make_image(image, "ats_gateway", "1");
    assert(!gw_firmware_image_check(image, GW_FIRMWARE_IMAGE_PREFIX - 1,
                                    "ats_gateway", NULL, 0));
    image[0] = 0;
    assert(!gw_firmware_image_check(image, sizeof(image), "ats_gateway",
                                    NULL, 0));
    make_image(image, "ats_gateway", "1");
    image[33] = 0;
    assert(!gw_firmware_image_check(image, sizeof(image), "ats_gateway",
                                    NULL, 0));
    /* Unterminated project name. */
    make_image(image, "ats_gateway", "1");
    memset(&image[80], 'a', 32);
    assert(!gw_firmware_image_check(image, sizeof(image), "ats_gateway",
                                    NULL, 0));
    assert(!gw_firmware_image_check(NULL, 200, "ats_gateway", NULL, 0));

    puts("test_gw_firmware_image: PASS");
    return 0;
}
