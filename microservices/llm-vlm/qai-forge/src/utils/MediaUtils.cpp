// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qai_forge/utils/MediaUtils.h"

#include "qai_forge/InternalDTOs.h"
#include "qai_forge/utils/AudioUtils.h"
#include "qai_forge/utils/ImageUtils.h"
#include "qai_forge/utils/Logger.h"

#include <stdexcept>
#include <unordered_set>

namespace qai_forge::media {
namespace {

bool isImageType(const std::string& type) {
    return type == "image_url" || type == "input_image";
}

std::string imageUrlFromPart(const json& part) {
    if (!part.is_object()) {
        return "";
    }
    json image_url = part.value("image_url", json(nullptr));
    if (image_url.is_string()) {
        return image_url.get<std::string>();
    }
    if (image_url.is_object()) {
        return image_url.value("url", "");
    }
    return "";
}

MediaItem parseAudioPart(const json& part,
                         std::size_t message_index,
                         std::size_t content_index,
                         const std::string& role,
                         std::uint64_t max_audio_duration_ms) {
    if (role != "user") {
        throw GenAIException(
            GenAIErrorCode::INVALID_MEDIA,
            "input_audio is only supported in user messages.", 400);
    }
    if (!part.contains("input_audio") || !part["input_audio"].is_object()) {
        throw GenAIException(
            GenAIErrorCode::INVALID_MEDIA,
            "input_audio content must contain an input_audio object.", 400);
    }

    const json& audio = part["input_audio"];
    if (!audio.contains("data") || !audio["data"].is_string() ||
        !audio.contains("format") || !audio["format"].is_string()) {
        throw GenAIException(
            GenAIErrorCode::INVALID_MEDIA,
            "input_audio requires string data and format fields.", 400);
    }

    const std::string format = audio["format"].get<std::string>();
    if (format != "wav" && format != "mp3") {
        throw GenAIException(
            GenAIErrorCode::INVALID_MEDIA,
            "input_audio.format must be either wav or mp3.", 400);
    }

    MediaItem item;
    item.kind = MediaKind::Audio;
    item.mime_type = format == "wav" ? "audio/wav" : "audio/mpeg";
    qai_forge::audio::ParsedAudio parsed =
        qai_forge::audio::AudioUtils::parseAudioBase64(
            audio["data"].get<std::string>(), format, max_audio_duration_ms);
    item.bytes = std::move(parsed.bytes);
    item.fingerprint = std::move(parsed.metadata.fingerprint);
    item.duration_ms = parsed.metadata.duration_ms;
    item.sample_rate = parsed.metadata.sample_rate;
    item.channels = parsed.metadata.channels;
    item.bits_per_sample = parsed.metadata.bits_per_sample;
    item.decoded_byte_count = parsed.metadata.decoded_byte_count;
    item.message_index = message_index;
    item.content_index = content_index;
    return item;
}

std::optional<MediaItem> parseImagePart(const json& part,
                                        std::size_t message_index,
                                        std::size_t content_index) {
    const std::string url = imageUrlFromPart(part);
    if (url.empty()) {
        return std::nullopt;
    }

    try {
        ImageData image_data = ImageUtils::resolveImage(url);
        std::vector<uint8_t> image_bytes =
            ImageUtils::base64Decode(image_data.base64_data);
        if (image_bytes.empty()) {
            throw std::runtime_error("Image decoded to empty binary data");
        }
        ImageUtils::validateImageSize(image_bytes.size());
        ImageUtils::validateImageFormat(image_bytes);

        MediaItem item;
        item.kind = MediaKind::Image;
        item.mime_type = image_data.mime_type.empty()
            ? "application/octet-stream"
            : image_data.mime_type;
        item.bytes = std::move(image_bytes);
        item.message_index = message_index;
        item.content_index = content_index;
        return item;
    } catch (const std::exception& error) {
        LOG_WARN("[MediaUtils] Skipping unresolved inline image: "
                 << error.what());
        return std::nullopt;
    }
}

} // namespace

MediaParseResult MediaUtils::parseMessages(
    const json& messages,
    const std::unordered_map<std::string, std::string>& audio_transcripts,
    std::uint64_t max_audio_duration_ms) {
    MediaParseResult result;
    result.runtime_messages = messages.is_array() ? messages : json::array();
    if (!result.runtime_messages.is_array()) {
        return result;
    }

    for (std::size_t message_index = 0;
         message_index < result.runtime_messages.size();
         ++message_index) {
        json& message = result.runtime_messages[message_index];
        if (!message.is_object()) {
            continue;
        }
        const std::string role = message.value("role", "");
        auto content_it = message.find("content");
        if (content_it == message.end() || !content_it->is_array()) {
            continue;
        }

        json rewritten = json::array();
        for (std::size_t content_index = 0;
             content_index < content_it->size();
             ++content_index) {
            const json& part = (*content_it)[content_index];
            if (!part.is_object()) {
                rewritten.push_back(part);
                continue;
            }

            const std::string type = part.value("type", "");
            if (type == "input_audio") {
                MediaItem item =
                    parseAudioPart(
                        part, message_index, content_index, role,
                        max_audio_duration_ms);
                const auto transcript = audio_transcripts.find(
                    audioMemoryKey(item.fingerprint));
                const bool historical_message =
                    message_index + 1 < result.runtime_messages.size();
                if (historical_message &&
                    transcript != audio_transcripts.end() &&
                    !transcript->second.empty()) {
                    rewritten.push_back({
                        {"type", "text"},
                        {"text", transcript->second}
                    });
                    continue;
                }
                const std::size_t media_index = result.media.size();
                result.media.push_back(std::move(item));
                rewritten.push_back(mediaRefPart(media_index));
                continue;
            }

            if (isImageType(type)) {
                std::optional<MediaItem> item =
                    parseImagePart(part, message_index, content_index);
                if (item.has_value()) {
                    const std::size_t media_index = result.media.size();
                    result.media.push_back(std::move(item.value()));
                    rewritten.push_back(mediaRefPart(media_index));
                }
                continue;
            }

            rewritten.push_back(part);
        }
        *content_it = std::move(rewritten);
    }

    return result;
}

bool MediaUtils::containsInputAudio(const json& messages) {
    if (!messages.is_array()) {
        return false;
    }
    for (const auto& message : messages) {
        if (!message.is_object() || !message.contains("content")) {
            continue;
        }
        const json& content = message["content"];
        if (!content.is_array()) {
            continue;
        }
        for (const auto& part : content) {
            if (part.is_object() && part.value("type", "") == "input_audio") {
                return true;
            }
        }
    }
    return false;
}

bool MediaUtils::isMediaRefPart(const json& part) {
    return part.is_object() && part.value("type", "") == "qai_media_ref" &&
           part.contains("index") && part["index"].is_number_unsigned();
}

std::optional<std::size_t> MediaUtils::mediaRefIndex(const json& part) {
    if (!isMediaRefPart(part)) {
        return std::nullopt;
    }
    return part["index"].get<std::size_t>();
}

json MediaUtils::mediaRefPart(std::size_t index) {
    return {{"type", "qai_media_ref"}, {"index", index}};
}

void MediaUtils::applyMultimodalRuntimeOrder(
    json& messages,
    const std::vector<MediaItem>& media,
    MultimodalRuntimeOrder order) {
    if (order == MultimodalRuntimeOrder::PreserveSourceOrder ||
        !messages.is_array()) {
        return;
    }

    for (auto& message : messages) {
        if (!message.is_object() || message.value("role", "") != "user" ||
            !message.contains("content") || !message["content"].is_array()) {
            continue;
        }

        json images = json::array();
        json text_and_other = json::array();
        json audio = json::array();
        for (auto& part : message["content"]) {
            const std::optional<std::size_t> index = mediaRefIndex(part);
            if (!index.has_value()) {
                text_and_other.push_back(std::move(part));
                continue;
            }
            if (index.value() >= media.size()) {
                throw GenAIException(
                    GenAIErrorCode::INVALID_REQUEST,
                    "Invalid media reference while applying runtime order.", 400);
            }
            json& destination = media[index.value()].kind == MediaKind::Image
                ? images
                : audio;
            destination.push_back(std::move(part));
        }

        json ordered = json::array();
        for (auto& part : images) ordered.push_back(std::move(part));
        for (auto& part : text_and_other) ordered.push_back(std::move(part));
        for (auto& part : audio) ordered.push_back(std::move(part));
        message["content"] = std::move(ordered);
    }
}

void MediaUtils::retainReferencedMedia(
    json& messages,
    std::vector<MediaItem>& media) {
    if (!messages.is_array()) {
        media.clear();
        return;
    }

    std::vector<MediaItem> retained;
    std::unordered_set<std::size_t> seen;
    for (auto& message : messages) {
        if (!message.is_object() || !message.contains("content") ||
            !message["content"].is_array()) {
            continue;
        }
        for (auto& part : message["content"]) {
            const std::optional<std::size_t> old_index = mediaRefIndex(part);
            if (!old_index.has_value()) {
                continue;
            }
            if (old_index.value() >= media.size()) {
                throw GenAIException(
                    GenAIErrorCode::INVALID_REQUEST,
                    "Invalid media reference in prepared messages.", 400);
            }
            if (!seen.insert(old_index.value()).second) {
                throw GenAIException(
                    GenAIErrorCode::INVALID_REQUEST,
                    "Duplicate media reference in prepared messages.", 400);
            }
            const std::size_t new_index = retained.size();
            retained.push_back(std::move(media[old_index.value()]));
            part["index"] = new_index;
        }
    }
    media = std::move(retained);
}

const char* MediaUtils::kindToWire(MediaKind kind) {
    return kind == MediaKind::Image ? "image" : "audio";
}

std::string MediaUtils::defaultMimeType(MediaKind kind) {
    return kind == MediaKind::Image ? "application/octet-stream" : "audio/wav";
}

std::string MediaUtils::audioMemoryKey(const std::string& fingerprint) {
    return "sha256:" + fingerprint;
}

} // namespace qai_forge::media
