// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace qai_forge::audio {

struct AudioMetadata {
    std::uint64_t duration_ms = 0;
    std::uint32_t sample_rate = 0;
    std::uint16_t channels = 0;
    std::uint16_t bits_per_sample = 0;
    std::size_t decoded_byte_count = 0;
    std::string fingerprint;
};

struct ParsedAudio {
    std::vector<std::uint8_t> bytes;
    AudioMetadata metadata;
};

class AudioUtils {
public:
    static constexpr std::uint64_t kProductMaxDurationMs = 30000;

    static std::vector<std::uint8_t> strictBase64Decode(
        const std::string& encoded);
    static AudioMetadata inspectWav(
        const std::vector<std::uint8_t>& bytes,
        std::uint64_t max_duration_ms = kProductMaxDurationMs);
    static AudioMetadata inspectMp3(
        const std::vector<std::uint8_t>& bytes,
        std::uint64_t max_duration_ms = kProductMaxDurationMs);
    static ParsedAudio parseWavBase64(
        const std::string& encoded,
        std::uint64_t max_duration_ms = kProductMaxDurationMs);
    static ParsedAudio parseAudioBase64(
        const std::string& encoded,
        const std::string& format,
        std::uint64_t max_duration_ms = kProductMaxDurationMs);
    static std::string sha256Hex(const std::vector<std::uint8_t>& bytes);
};

} // namespace qai_forge::audio
