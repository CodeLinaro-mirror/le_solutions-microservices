// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qai_forge/utils/AudioUtils.h"

#include "qai_forge/InternalDTOs.h"

#include <openssl/evp.h>

#include <array>
#include <iomanip>
#include <limits>
#include <memory>
#include <sstream>

namespace qai_forge::audio {
namespace {

[[noreturn]] void invalidWav(const std::string& message) {
    throw GenAIException(GenAIErrorCode::INVALID_MEDIA, message, 400);
}

std::uint16_t readLe16(const std::vector<std::uint8_t>& bytes,
                       std::size_t offset) {
    if (offset > bytes.size() || bytes.size() - offset < 2) {
        invalidWav("WAV metadata is truncated.");
    }
    return static_cast<std::uint16_t>(bytes[offset]) |
        (static_cast<std::uint16_t>(bytes[offset + 1]) << 8);
}

std::uint32_t readLe32(const std::vector<std::uint8_t>& bytes,
                       std::size_t offset) {
    if (offset > bytes.size() || bytes.size() - offset < 4) {
        invalidWav("WAV metadata is truncated.");
    }
    return static_cast<std::uint32_t>(bytes[offset]) |
        (static_cast<std::uint32_t>(bytes[offset + 1]) << 8) |
        (static_cast<std::uint32_t>(bytes[offset + 2]) << 16) |
        (static_cast<std::uint32_t>(bytes[offset + 3]) << 24);
}

bool hasTag(const std::vector<std::uint8_t>& bytes,
            std::size_t offset,
            const char (&tag)[5]) {
    return offset <= bytes.size() && bytes.size() - offset >= 4 &&
        bytes[offset] == static_cast<std::uint8_t>(tag[0]) &&
        bytes[offset + 1] == static_cast<std::uint8_t>(tag[1]) &&
        bytes[offset + 2] == static_cast<std::uint8_t>(tag[2]) &&
        bytes[offset + 3] == static_cast<std::uint8_t>(tag[3]);
}

int base64Value(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

} // namespace

std::vector<std::uint8_t> AudioUtils::strictBase64Decode(
    const std::string& encoded) {
    if (encoded.empty() || encoded.size() % 4 != 0) {
        throw GenAIException(
            GenAIErrorCode::INVALID_MEDIA,
            "input_audio.data must be valid non-empty base64.", 400);
    }

    std::size_t padding = 0;
    if (encoded.back() == '=') {
        padding = 1;
        if (encoded.size() > 1 && encoded[encoded.size() - 2] == '=') {
            padding = 2;
        }
    }
    const std::size_t unpadded = encoded.size() - padding;
    if (unpadded == 0) {
        throw GenAIException(
            GenAIErrorCode::INVALID_MEDIA,
            "input_audio.data has invalid base64 padding.", 400);
    }
    for (std::size_t i = 0; i < unpadded; ++i) {
        if (base64Value(static_cast<unsigned char>(encoded[i])) < 0) {
            throw GenAIException(
                GenAIErrorCode::INVALID_MEDIA,
                "input_audio.data must be valid base64.", 400);
        }
    }
    for (std::size_t i = unpadded; i < encoded.size(); ++i) {
        if (encoded[i] != '=') {
            throw GenAIException(
                GenAIErrorCode::INVALID_MEDIA,
                "input_audio.data has invalid base64 padding.", 400);
        }
    }
    if ((padding == 2 &&
         (base64Value(static_cast<unsigned char>(encoded[unpadded - 1])) & 0x0f) != 0) ||
        (padding == 1 &&
         (base64Value(static_cast<unsigned char>(encoded[unpadded - 1])) & 0x03) != 0)) {
        throw GenAIException(
            GenAIErrorCode::INVALID_MEDIA,
            "input_audio.data has invalid base64 padding bits.", 400);
    }

    std::vector<std::uint8_t> decoded;
    decoded.reserve((encoded.size() / 4) * 3 - padding);
    for (std::size_t i = 0; i < encoded.size(); i += 4) {
        const std::uint32_t value =
            (static_cast<std::uint32_t>(base64Value(encoded[i])) << 18) |
            (static_cast<std::uint32_t>(base64Value(encoded[i + 1])) << 12) |
            (encoded[i + 2] == '=' ? 0u :
                static_cast<std::uint32_t>(base64Value(encoded[i + 2])) << 6) |
            (encoded[i + 3] == '=' ? 0u :
                static_cast<std::uint32_t>(base64Value(encoded[i + 3])));
        decoded.push_back(static_cast<std::uint8_t>((value >> 16) & 0xff));
        if (encoded[i + 2] != '=') {
            decoded.push_back(static_cast<std::uint8_t>((value >> 8) & 0xff));
        }
        if (encoded[i + 3] != '=') {
            decoded.push_back(static_cast<std::uint8_t>(value & 0xff));
        }
    }
    if (decoded.empty()) {
        throw GenAIException(
            GenAIErrorCode::INVALID_MEDIA,
            "input_audio.data decoded to empty bytes.", 400);
    }
    return decoded;
}

AudioMetadata AudioUtils::inspectWav(
    const std::vector<std::uint8_t>& bytes,
    std::uint64_t max_duration_ms) {
    if (bytes.size() < 12 || !hasTag(bytes, 0, "RIFF")) {
        invalidWav("input_audio must contain a RIFF WAV file.");
    }
    if (!hasTag(bytes, 8, "WAVE")) {
        invalidWav("input_audio RIFF container must use WAVE format.");
    }

    const std::uint64_t declared_riff_end =
        static_cast<std::uint64_t>(readLe32(bytes, 4)) + 8u;
    if (declared_riff_end < 12 || declared_riff_end > bytes.size()) {
        invalidWav("WAV RIFF size is invalid or truncated.");
    }
    const std::size_t riff_end = static_cast<std::size_t>(declared_riff_end);

    bool found_fmt = false;
    bool found_data = false;
    std::uint16_t channels = 0;
    std::uint32_t sample_rate = 0;
    std::uint32_t byte_rate = 0;
    std::uint16_t block_align = 0;
    std::uint16_t bits_per_sample = 0;
    std::uint64_t data_bytes = 0;

    std::size_t offset = 12;
    while (offset < riff_end) {
        if (riff_end - offset < 8) {
            invalidWav("WAV chunk header is truncated.");
        }
        const std::uint32_t chunk_size = readLe32(bytes, offset + 4);
        const std::uint64_t data_start = static_cast<std::uint64_t>(offset) + 8u;
        const std::uint64_t data_end = data_start + chunk_size;
        if (data_end > riff_end) {
            invalidWav("WAV chunk size exceeds the RIFF container.");
        }

        if (hasTag(bytes, offset, "fmt ")) {
            if (found_fmt || chunk_size < 16) {
                invalidWav("WAV must contain one valid fmt chunk.");
            }
            const std::size_t fmt = offset + 8;
            const std::uint16_t audio_format = readLe16(bytes, fmt);
            channels = readLe16(bytes, fmt + 2);
            sample_rate = readLe32(bytes, fmt + 4);
            byte_rate = readLe32(bytes, fmt + 8);
            block_align = readLe16(bytes, fmt + 12);
            bits_per_sample = readLe16(bytes, fmt + 14);
            if ((audio_format != 1 && audio_format != 3) || channels == 0 ||
                sample_rate == 0 || byte_rate == 0 || block_align == 0 ||
                bits_per_sample == 0 || bits_per_sample % 8 != 0) {
                invalidWav("WAV fmt metadata is invalid or unsupported.");
            }
            const std::uint64_t expected_align =
                static_cast<std::uint64_t>(channels) * (bits_per_sample / 8u);
            const std::uint64_t expected_rate =
                static_cast<std::uint64_t>(sample_rate) * expected_align;
            if (expected_align != block_align || expected_rate != byte_rate) {
                invalidWav("WAV block alignment or byte rate is invalid.");
            }
            found_fmt = true;
        } else if (hasTag(bytes, offset, "data")) {
            if (data_bytes > std::numeric_limits<std::uint64_t>::max() - chunk_size) {
                invalidWav("WAV data size overflow.");
            }
            data_bytes += chunk_size;
            found_data = true;
        }

        const std::uint64_t padded_end = data_end + (chunk_size & 1u);
        if (padded_end > riff_end) {
            invalidWav("WAV chunk padding exceeds the RIFF container.");
        }
        offset = static_cast<std::size_t>(padded_end);
    }

    if (!found_fmt) invalidWav("WAV fmt chunk is missing.");
    if (!found_data || data_bytes == 0) invalidWav("WAV data chunk is missing or empty.");
    if (data_bytes % block_align != 0) {
        invalidWav("WAV data size is not aligned to complete samples.");
    }

    const std::uint64_t rounding =
        static_cast<std::uint64_t>(byte_rate) - 1u;
    if (data_bytes >
        (std::numeric_limits<std::uint64_t>::max() - rounding) / 1000u) {
        invalidWav("WAV duration calculation overflow.");
    }
    const std::uint64_t duration_ms =
        (data_bytes * 1000u + rounding) / byte_rate;
    if (max_duration_ms > 0 && duration_ms > max_duration_ms) {
        throw GenAIException(
            GenAIErrorCode::AUDIO_DURATION_EXCEEDED,
            "Each input_audio clip must be 30 seconds or less.", 400);
    }

    AudioMetadata metadata;
    metadata.duration_ms = duration_ms;
    metadata.sample_rate = sample_rate;
    metadata.channels = channels;
    metadata.bits_per_sample = bits_per_sample;
    metadata.decoded_byte_count = bytes.size();
    metadata.fingerprint = sha256Hex(bytes);
    return metadata;
}

ParsedAudio AudioUtils::parseWavBase64(
    const std::string& encoded,
    std::uint64_t max_duration_ms) {
    ParsedAudio parsed;
    parsed.bytes = strictBase64Decode(encoded);
    parsed.metadata = inspectWav(parsed.bytes, max_duration_ms);
    return parsed;
}

std::string AudioUtils::sha256Hex(
    const std::vector<std::uint8_t>& bytes) {
    using Context = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;
    Context context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!context || EVP_DigestInit_ex(context.get(), EVP_sha256(), nullptr) != 1 ||
        EVP_DigestUpdate(context.get(), bytes.data(), bytes.size()) != 1) {
        throw std::runtime_error("Failed to calculate audio SHA-256 fingerprint");
    }
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int digest_size = 0;
    if (EVP_DigestFinal_ex(context.get(), digest.data(), &digest_size) != 1) {
        throw std::runtime_error("Failed to finalize audio SHA-256 fingerprint");
    }
    std::ostringstream output;
    for (unsigned int i = 0; i < digest_size; ++i) {
        output << std::hex << std::setw(2) << std::setfill('0')
               << static_cast<unsigned int>(digest[i]);
    }
    return output.str();
}

} // namespace qai_forge::audio
