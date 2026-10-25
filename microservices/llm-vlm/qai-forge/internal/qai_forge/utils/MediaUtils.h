// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/adapters/ModelAdapter.h"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

using json = nlohmann::ordered_json;

namespace qai_forge::media {

enum class MediaKind {
    Image,
    Audio
};

struct MediaItem {
    MediaKind kind;
    std::string mime_type;
    std::vector<uint8_t> bytes;
    std::string fingerprint;
    std::uint64_t duration_ms = 0;
    std::uint32_t sample_rate = 0;
    std::uint16_t channels = 0;
    std::uint16_t bits_per_sample = 0;
    std::size_t decoded_byte_count = 0;
    std::optional<std::size_t> message_index;
    std::optional<std::size_t> content_index;
};

struct MediaParseResult {
    json runtime_messages = json::array();
    std::vector<MediaItem> media;
};

class MediaUtils {
public:
    static MediaParseResult parseMessages(
        const json& messages,
        const std::unordered_map<std::string, std::string>& audio_transcripts = {},
        std::uint64_t max_audio_duration_ms = 30000);
    static bool containsInputAudio(const json& messages);
    static bool isMediaRefPart(const json& part);
    static std::optional<std::size_t> mediaRefIndex(const json& part);
    static json mediaRefPart(std::size_t index);
    static void applyMultimodalRuntimeOrder(
        json& messages,
        const std::vector<MediaItem>& media,
        MultimodalRuntimeOrder order);
    static void retainReferencedMedia(
        json& messages,
        std::vector<MediaItem>& media);
    static const char* kindToWire(MediaKind kind);
    static std::string defaultMimeType(MediaKind kind);
    static std::string audioMemoryKey(const std::string& fingerprint);
};

} // namespace qai_forge::media
