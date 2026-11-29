// Host test suite for detail/image_crc.h (the OTA image check).
//
//   make crc     build and run
//
// The page computes the same CRC in JavaScript (otaCrc() in ConfigWebPages.h);
// the vectors below are the standard ones, which that function gives too.

#include <cstdio>
#include <cstring>
#include <vector>
#include "detail/image_crc.h"

using namespace acp_detail;

static int g_fail = 0;
static int g_run  = 0;

static void check(bool ok, const char* what, int line, uint32_t got) {
    g_run++;
    if (!ok) {
        g_fail++;
        printf("  FAIL line %d: %s -> %08lx\n", line, what, (unsigned long)got);
    }
}
#define CHECK_CRC(got, want, what) check((got) == (want), (what), __LINE__, (got))

static uint32_t crcOf(const void* p, size_t n) {
    return imageCrcFinal(imageCrcUpdate(IMAGE_CRC_INIT, (const uint8_t*)p, n));
}

// Bit by bit, straight from the polynomial: the reference the table must match.
static uint32_t crcRef(const uint8_t* p, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
    }
    return c ^ 0xFFFFFFFFu;
}

int main() {
    printf("image CRC suite\n");

    CHECK_CRC(crcOf("", 0), 0x00000000u, "empty");
    CHECK_CRC(crcOf("123456789", 9), 0xCBF43926u, "check value");
    const char* fox = "The quick brown fox jumps over the lazy dog";
    CHECK_CRC(crcOf(fox, strlen(fox)), 0x414FA339u, "fox");

    // An image-sized buffer, fed in uneven chunks as the upload handler and
    // the flash readback do: the same result as in one go and as the reference.
    std::vector<uint8_t> img(600 * 1024 + 7);
    uint32_t x = 12345;
    for (auto& b : img) { x = x * 1103515245u + 12345u; b = (uint8_t)(x >> 16); }
    img[0] = 0xE9;
    const uint32_t ref = crcRef(img.data(), img.size());
    CHECK_CRC(crcOf(img.data(), img.size()), ref, "whole image");

    const size_t sizes[] = {1, 3, 256, 1436, 4096};
    for (size_t step : sizes) {
        uint32_t c = IMAGE_CRC_INIT;
        for (size_t off = 0; off < img.size(); off += step) {
            size_t n = img.size() - off < step ? img.size() - off : step;
            c = imageCrcUpdate(c, img.data() + off, n);
        }
        char what[48];
        snprintf(what, sizeof(what), "chunks of %zu", step);
        CHECK_CRC(imageCrcFinal(c), ref, what);
    }

    // One flipped bit anywhere changes it.
    img[300000] ^= 0x10;
    uint32_t flipped = crcOf(img.data(), img.size());
    check(flipped != ref, "one bit flipped", __LINE__, flipped);

    printf("%d checks, %d failed\n", g_run, g_fail);
    if (g_fail == 0) printf("ALL PASSED\n");
    return g_fail ? 1 : 0;
}
