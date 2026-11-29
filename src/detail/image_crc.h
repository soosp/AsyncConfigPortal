#pragma once

/**
 * @file image_crc.h
 * @brief CRC-32 (IEEE 802.3, the zlib/PNG one) for checking an OTA image.
 *
 * The OTA page computes the same CRC over the file in the browser and sends it
 * with the upload; the device computes it over what arrived and over what was
 * written, and refuses an image where either differs. CRC-32 rather than a
 * cryptographic hash: this is for damage — a flipped bit in transit, in RAM or
 * in flash — not for an attacker, and in the browser it is a dozen lines,
 * where a hash would need a library (crypto.subtle exists only over HTTPS).
 *
 * Nibble-table form: 64 bytes of table, two lookups a byte — a 500 kB image in
 * a few tens of milliseconds on an ESP8266.
 */

#include <stdint.h>
#include <stddef.h>

namespace acp_detail {

/// Start value; pass the running value back in for each chunk.
constexpr uint32_t IMAGE_CRC_INIT = 0xFFFFFFFFu;

inline uint32_t imageCrcUpdate(uint32_t crc, const uint8_t* p, size_t n) {
    static const uint32_t T[16] = {
        0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu,
        0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
        0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
        0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu,
    };
    while (n--) {
        crc ^= *p++;
        crc = (crc >> 4) ^ T[crc & 0x0F];
        crc = (crc >> 4) ^ T[crc & 0x0F];
    }
    return crc;
}

/// The finished CRC, as the browser and zlib report it.
inline uint32_t imageCrcFinal(uint32_t crc) { return crc ^ 0xFFFFFFFFu; }

} // namespace acp_detail
