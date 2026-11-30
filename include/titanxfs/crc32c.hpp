#pragma once

#include <cstdint>
#include <cstddef>
#include <cstring>
#include <span>
#include <array>
#include <bit>

namespace titanxfs {

namespace detail {
constexpr std::array<uint32_t, 256> GenerateCrc32cTable() noexcept {
    constexpr uint32_t polynomial = 0x82F63B78; // Castagnoli polynomial
    std::array<uint32_t, 256> tbl{};
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (size_t j = 0; j < 8; ++j) {
            c = (c & 1) ? (polynomial ^ (c >> 1)) : (c >> 1);
        }
        tbl[i] = c;
    }
    return tbl;
}
inline constexpr auto Crc32cTable = GenerateCrc32cTable();
} // namespace detail

class Crc32c {
public:
    static uint32_t Calculate(std::span<const uint8_t> data, uint32_t initial = 0xFFFFFFFFU) noexcept {
        uint32_t crc = initial;
        for (uint8_t byte : data) {
            crc = detail::Crc32cTable[(crc ^ byte) & 0xFFU] ^ (crc >> 8);
        }
        return crc ^ 0xFFFFFFFFU;
    }

    // Calculate Castagnoli CRC32C treating the 4-byte checksum field at crcOffset as zero.
    static uint32_t CalculateZeroed(std::span<const uint8_t> data, size_t crcOffset) noexcept {
        if (crcOffset + 4 > data.size()) return 0;
        uint32_t crc = 0xFFFFFFFFU;
        for (size_t i = 0; i < data.size(); ++i) {
            const uint8_t byte = (i >= crcOffset && i < crcOffset + 4) ? 0U : data[i];
            crc = detail::Crc32cTable[(crc ^ byte) & 0xFFU] ^ (crc >> 8);
        }
        return crc ^ 0xFFFFFFFFU;
    }

    // Stamp authentic XFS v5 Little-Endian (__le32) CRC32C at crcOffset over the full span.
    static void StampLittleEndian(std::span<uint8_t> data, size_t crcOffset) noexcept {
        if (crcOffset + 4 > data.size()) return;
        uint32_t calc = CalculateZeroed(data, crcOffset);
        uint32_t leCrc = (std::endian::native == std::endian::big) ? std::byteswap(calc) : calc;
        std::memcpy(data.data() + crcOffset, &leCrc, 4);
    }

    // Verify authentic XFS v5 Little-Endian (__le32) CRC32C stored at crcOffset over the full span.
    static bool VerifyLittleEndian(std::span<const uint8_t> data, size_t crcOffset) noexcept {
        if (crcOffset + 4 > data.size()) return false;
        uint32_t storedLe = 0;
        std::memcpy(&storedLe, data.data() + crcOffset, 4);
        uint32_t calc = CalculateZeroed(data, crcOffset);
        uint32_t expectedLe = (std::endian::native == std::endian::big) ? std::byteswap(calc) : calc;
        return storedLe == expectedLe;
    }

    // Stamp Big-Endian CRC32C at crcOffset over the full span (utility helper).
    static void StampBigEndian(std::span<uint8_t> data, size_t crcOffset) noexcept {
        if (crcOffset + 4 > data.size()) return;
        uint32_t calc = CalculateZeroed(data, crcOffset);
        uint32_t beCrc = (std::endian::native == std::endian::little) ? std::byteswap(calc) : calc;
        std::memcpy(data.data() + crcOffset, &beCrc, 4);
    }

    // Verify Big-Endian CRC32C stored at crcOffset over the full span (utility helper).
    static bool VerifyBigEndian(std::span<const uint8_t> data, size_t crcOffset) noexcept {
        if (crcOffset + 4 > data.size()) return false;
        uint32_t storedBe = 0;
        std::memcpy(&storedBe, data.data() + crcOffset, 4);
        uint32_t calc = CalculateZeroed(data, crcOffset);
        uint32_t expectedBe = (std::endian::native == std::endian::little) ? std::byteswap(calc) : calc;
        return storedBe == expectedBe;
    }
};

} // namespace titanxfs
