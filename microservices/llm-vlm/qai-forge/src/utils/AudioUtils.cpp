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

[[noreturn]] void invalidMp3(const std::string& message) {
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

struct Mp3FrameHeader {
    int version = 0;
    int layer = 0;
    std::uint32_t sample_rate = 0;
    std::uint16_t channels = 0;
    std::uint32_t frame_size = 0;
    std::uint16_t samples_per_frame = 0;
};

std::size_t skipId3v2Tag(const std::vector<std::uint8_t>& bytes) {
    if (bytes.size() < 3 || bytes[0] != 'I' || bytes[1] != 'D' ||
        bytes[2] != '3') {
        return 0;
    }
    if (bytes.size() < 10) {
        invalidMp3("MP3 ID3 metadata is truncated.");
    }

    const std::uint8_t flags = bytes[5];
    std::uint32_t tag_size = 0;
    for (std::size_t index = 6; index < 10; ++index) {
        if ((bytes[index] & 0x80u) != 0) {
            invalidMp3("MP3 ID3 metadata has an invalid size.");
        }
        tag_size = (tag_size << 7) | bytes[index];
    }

    std::uint64_t end = 10u + tag_size;
    if ((flags & 0x10u) != 0) {
        end += 10u;
    }
    if (end > bytes.size()) {
        invalidMp3("MP3 ID3 metadata exceeds the input size.");
    }
    return static_cast<std::size_t>(end);
}

std::size_t withoutId3v1Trailer(const std::vector<std::uint8_t>& bytes) {
    if (bytes.size() >= 128 &&
        bytes[bytes.size() - 128] == 'T' &&
        bytes[bytes.size() - 127] == 'A' &&
        bytes[bytes.size() - 126] == 'G') {
        return bytes.size() - 128;
    }
    return bytes.size();
}

Mp3FrameHeader parseMp3FrameHeader(const std::vector<std::uint8_t>& bytes,
                                   std::size_t offset) {
    if (offset > bytes.size() || bytes.size() - offset < 4) {
        invalidMp3("MP3 frame header is truncated.");
    }

    const std::uint8_t first = bytes[offset];
    const std::uint8_t second = bytes[offset + 1];
    const std::uint8_t third = bytes[offset + 2];
    const std::uint8_t fourth = bytes[offset + 3];
    if (first != 0xffu || (second & 0xe0u) != 0xe0u) {
        invalidMp3("MP3 frame sync is invalid.");
    }

    const int version_bits = (second >> 3) & 0x03;
    const int layer_bits = (second >> 1) & 0x03;
    const int bitrate_index = (third >> 4) & 0x0f;
    const int sample_rate_index = (third >> 2) & 0x03;
    const int padding = (third >> 1) & 0x01;
    const int channel_mode = (fourth >> 6) & 0x03;

    if (version_bits == 1 || layer_bits == 0 || bitrate_index == 0 ||
        bitrate_index == 15 || sample_rate_index == 3) {
        invalidMp3("MP3 frame metadata is invalid or unsupported.");
    }

    const int version = version_bits == 3 ? 1 : (version_bits == 2 ? 2 : 25);
    const int layer = 4 - layer_bits;
    static constexpr std::array<int, 16> kMpeg1Layer1 = {
        0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448, 0
    };
    static constexpr std::array<int, 16> kMpeg1Layer2 = {
        0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 0
    };
    static constexpr std::array<int, 16> kMpeg1Layer3 = {
        0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0
    };
    static constexpr std::array<int, 16> kMpeg2Layer1 = {
        0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256, 0
    };
    static constexpr std::array<int, 16> kMpeg2Layer2Or3 = {
        0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0
    };
    static constexpr std::array<int, 3> kMpeg1SampleRates = {
        44100, 48000, 32000
    };

    const std::uint32_t base_sample_rate =
        static_cast<std::uint32_t>(kMpeg1SampleRates[sample_rate_index]);
    const std::uint32_t sample_rate = version == 1
        ? base_sample_rate
        : (version == 2 ? base_sample_rate / 2u : base_sample_rate / 4u);
    const int bitrate_kbps = version == 1
        ? (layer == 1 ? kMpeg1Layer1[bitrate_index]
                      : (layer == 2 ? kMpeg1Layer2[bitrate_index]
                                    : kMpeg1Layer3[bitrate_index]))
        : (layer == 1 ? kMpeg2Layer1[bitrate_index]
                      : kMpeg2Layer2Or3[bitrate_index]);
    if (bitrate_kbps == 0 || sample_rate == 0) {
        invalidMp3("MP3 frame bitrate or sample rate is invalid.");
    }

    const std::uint64_t bitrate_bps =
        static_cast<std::uint64_t>(bitrate_kbps) * 1000u;
    std::uint64_t frame_size = 0;
    std::uint16_t samples_per_frame = 0;
    if (layer == 1) {
        frame_size = ((12u * bitrate_bps) / sample_rate + padding) * 4u;
        samples_per_frame = 384;
    } else if (layer == 2 || version == 1) {
        frame_size = (144u * bitrate_bps) / sample_rate + padding;
        samples_per_frame = 1152;
    } else {
        frame_size = (72u * bitrate_bps) / sample_rate + padding;
        samples_per_frame = 576;
    }
    if (frame_size < 4 || frame_size > std::numeric_limits<std::uint32_t>::max()) {
        invalidMp3("MP3 frame size is invalid.");
    }

    return {
        version,
        layer,
        sample_rate,
        static_cast<std::uint16_t>(channel_mode == 3 ? 1 : 2),
        static_cast<std::uint32_t>(frame_size),
        samples_per_frame
    };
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

AudioMetadata AudioUtils::inspectMp3(
    const std::vector<std::uint8_t>& bytes,
    std::uint64_t max_duration_ms) {
    const std::size_t end = withoutId3v1Trailer(bytes);
    std::size_t offset = skipId3v2Tag(bytes);
    if (offset >= end) {
        invalidMp3("input_audio must contain an MP3 audio stream.");
    }

    bool first_frame = true;
    Mp3FrameHeader first_header;
    std::uint64_t sample_count = 0;
    while (offset < end) {
        const Mp3FrameHeader header = parseMp3FrameHeader(bytes, offset);
        if (header.frame_size > end - offset) {
            invalidMp3("MP3 frame exceeds the input size.");
        }
        if (first_frame) {
            first_header = header;
            first_frame = false;
        } else if (header.version != first_header.version ||
                   header.layer != first_header.layer ||
                   header.sample_rate != first_header.sample_rate ||
                   header.channels != first_header.channels) {
            invalidMp3("MP3 stream changes its audio format between frames.");
        }
        if (sample_count > std::numeric_limits<std::uint64_t>::max() -
                header.samples_per_frame) {
            invalidMp3("MP3 duration calculation overflow.");
        }
        sample_count += header.samples_per_frame;

        const std::uint64_t rounding = first_header.sample_rate - 1u;
        if (sample_count >
            (std::numeric_limits<std::uint64_t>::max() - rounding) / 1000u) {
            invalidMp3("MP3 duration calculation overflow.");
        }
        const std::uint64_t duration_ms =
            (sample_count * 1000u + rounding) / first_header.sample_rate;
        if (max_duration_ms > 0 && duration_ms > max_duration_ms) {
            throw GenAIException(
                GenAIErrorCode::AUDIO_DURATION_EXCEEDED,
                "Each input_audio clip must be 30 seconds or less.", 400);
        }
        offset += header.frame_size;
    }
    if (first_frame || sample_count == 0) {
        invalidMp3("input_audio must contain an MP3 audio stream.");
    }

    const std::uint64_t rounding = first_header.sample_rate - 1u;
    const std::uint64_t duration_ms =
        (sample_count * 1000u + rounding) / first_header.sample_rate;
    AudioMetadata metadata;
    metadata.duration_ms = duration_ms;
    metadata.sample_rate = first_header.sample_rate;
    metadata.channels = first_header.channels;
    metadata.decoded_byte_count = bytes.size();
    metadata.fingerprint = sha256Hex(bytes);
    return metadata;
}

ParsedAudio AudioUtils::parseAudioBase64(
    const std::string& encoded,
    const std::string& format,
    std::uint64_t max_duration_ms) {
    ParsedAudio parsed;
    parsed.bytes = strictBase64Decode(encoded);
    if (format == "wav") {
        parsed.metadata = inspectWav(parsed.bytes, max_duration_ms);
    } else if (format == "mp3") {
        parsed.metadata = inspectMp3(parsed.bytes, max_duration_ms);
    } else {
        throw GenAIException(
            GenAIErrorCode::INVALID_MEDIA,
            "input_audio.format must be either wav or mp3.", 400);
    }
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
