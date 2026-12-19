#include "TelemetryCodec.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <random>
#include <span>
#include <string_view>

namespace
{
using namespace telemetry::protocol;

// Check the wire format independently of the production encoder and decoder.
constexpr std::array<std::uint8_t, 8> header{0x54, 0x4c, 0x52, 0x59, 0, 1, 0, 32};

std::uint64_t bigEndian(std::span<const std::byte> bytes)
{
    std::uint64_t value = 0;
    for (const auto byte : bytes) {
        value = value * 256 + std::to_integer<std::uint8_t>(byte);
    }
    return value;
}

DecodeError expectedError(std::span<const std::byte> input)
{
    if (input.size() != 32) {
        return DecodeError::InvalidSize;
    }
    for (std::size_t index = 0; index < header.size(); ++index) {
        if (input[index] != std::byte{header[index]}) {
            if (index < 4) {
                return DecodeError::InvalidMagic;
            }
            return index < 6 ? DecodeError::UnsupportedVersion
                             : DecodeError::InvalidDeclaredFrameSize;
        }
    }
    return DecodeError::None;
}

bool checkInput(std::span<const std::byte> input)
{
    const auto expected = expectedError(input);
    const auto decoded = decode(input);
    if (decoded.error != expected ||
        static_cast<bool>(decoded) != (expected == DecodeError::None)) {
        return false;
    }
    if (!decoded) {
        return true;
    }
    const auto &record = decoded.record;
    if (record.sensorId != bigEndian(input.subspan(8, 4)) ||
        record.metricId != bigEndian(input.subspan(12, 4)) ||
        record.timestampNs != bigEndian(input.subspan(16, 8)) ||
        std::bit_cast<std::uint64_t>(record.value) != bigEndian(input.subspan(24, 8))) {
        return false;
    }
    return std::ranges::equal(encode(record), input);
}

#ifndef TELEMETRY_LIBFUZZER
bool parseNumber(std::string_view text, std::uint64_t &value)
{
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    return result.ec == std::errc{} && result.ptr == text.data() + text.size();
}

int run(std::uint64_t seed, std::uint64_t cases)
{
    std::mt19937_64 random(seed);
    std::array<std::uint64_t, 5> counts{};
    std::cout << "codec fuzz seed=" << seed << " cases=" << cases << std::endl;
    for (std::uint64_t iteration = 0; iteration < cases; ++iteration) {
        // Deliberately vary the address alignment as well as length and bytes.
        std::array<std::byte, 136> buffer{};
        const auto offset = static_cast<std::size_t>(random() % 8);
        auto bytes = std::span{buffer}.subspan(offset, 128);
        for (auto &byte : bytes) {
            byte = std::byte{static_cast<std::uint8_t>(random() & 0xffU)};
        }
        std::size_t size = 32;
        if (iteration % 6 == 0) {
            size = static_cast<std::size_t>(random() % 129);
        } else {
            for (std::size_t index = 0; index < header.size(); ++index) {
                bytes[index] = std::byte{header[index]};
            }
            const auto flip = [&](std::size_t index) {
                bytes[index] ^= std::byte{static_cast<std::uint8_t>(1U << (random() % 8))};
            };
            switch (iteration % 6) {
            case 1: // valid header, arbitrary payload bits
                break;
            case 2:
                flip(static_cast<std::size_t>(random() % 4));
                break;
            case 3:
                flip(4 + static_cast<std::size_t>(random() % 2));
                break;
            case 4:
                flip(6 + static_cast<std::size_t>(random() % 2));
                break;
            default: // mixed header errors, including validation priority
                flip(static_cast<std::size_t>(random() % 8));
                flip(static_cast<std::size_t>(random() % 8));
                break;
            }
        }
        const auto input = bytes.first(size);
        if (!checkInput(input)) {
            std::cerr << "codec fuzz mismatch seed=" << seed << " iteration=" << iteration
                      << " offset=" << offset << " size=" << size << " hex=";
            for (const auto byte : input) {
                std::cerr << std::hex << std::setw(2) << std::setfill('0')
                          << std::to_integer<unsigned>(byte);
            }
            std::cerr << '\n';
            return EXIT_FAILURE;
        }
        ++counts[static_cast<std::size_t>(expectedError(input))];
    }
    std::cout << "valid=" << counts[0] << " invalid_size=" << counts[1]
              << " invalid_magic=" << counts[2] << " invalid_version=" << counts[3]
              << " invalid_length=" << counts[4] << " verified=PASS\n";
    return EXIT_SUCCESS;
}
#endif
} // namespace

#ifdef TELEMETRY_LIBFUZZER
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    if (!checkInput(std::as_bytes(std::span{data, size}))) {
        std::abort(); // libFuzzer saves the failing input as an artifact.
    }
    return 0;
}
#else
int main(int argc, char* argv[])
{
    std::uint64_t seed = 20261202;
    std::uint64_t cases = 4096;
    if (argc != 1 && (argc != 3 || !parseNumber(argv[1], seed) || !parseNumber(argv[2], cases) ||
                      cases == 0 || cases > 10000000)) {
        std::cerr << "Usage: telemetry-codec-fuzz-test [SEED CASES (1..10000000)]\n";
        return 2;
    }
    return run(seed, cases);
}
#endif
