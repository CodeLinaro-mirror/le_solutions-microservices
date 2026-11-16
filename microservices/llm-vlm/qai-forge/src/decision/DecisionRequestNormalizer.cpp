// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qai_forge/decision/DecisionRequestNormalizer.h"

#include "qai_forge/decision/DecisionScoring.h"
#include "qai_forge/utils/AudioUtils.h"
#include "qai_forge/utils/ImageUtils.h"

#include <cctype>
#include <set>
#include <stdexcept>
#include <utility>

namespace {

void stripWhitespace(std::string& value) {
    auto output = value.begin();
    for (auto input = value.begin(); input != value.end(); ++input) {
        if (!std::isspace(static_cast<unsigned char>(*input))) {
            *output++ = *input;
        }
    }
    value.erase(output, value.end());
}

[[noreturn]] void invalidRequest(const std::string& message) {
    throw GenAIException(GenAIErrorCode::INVALID_REQUEST, message);
}

[[noreturn]] void invalidMedia(const std::string& message) {
    throw GenAIException(GenAIErrorCode::INVALID_MEDIA, message);
}

// Strip the prefix in place to avoid copying the base64 payload.
std::string takeDataUrlMimeAndPayload(std::string& value,
                                      const char* error_message) {
    static constexpr char kBase64Marker[] = ";base64,";
    static constexpr std::size_t kMarkerSize = sizeof(kBase64Marker) - 1;
    if (value.rfind("data:", 0) != 0) {
        invalidMedia("decision media must be a base64 data URL");
    }

    const auto marker = value.find(kBase64Marker);
    if (marker == std::string::npos) {
        invalidMedia(error_message);
    }
    const auto mime_end = value.find(';', 5);
    if (mime_end == std::string::npos || mime_end > marker) {
        invalidMedia(error_message);
    }
    std::string mime_type = value.substr(5, mime_end - 5);
    value.erase(0, marker + kMarkerSize);
    return mime_type;
}

qai_forge::media::MediaItem parseTopLevelMedia(std::string& url) {
    qai_forge::media::MediaItem item;
    std::string encoded = std::move(url);
    item.mime_type = takeDataUrlMimeAndPayload(
        encoded, "decision media must be a base64 data URL");
    stripWhitespace(encoded);
    item.bytes = qai_forge::audio::AudioUtils::strictBase64Decode(
        encoded);
    if (item.bytes.empty()) {
        invalidMedia("decision media decoded to empty binary data");
    }

    if (item.mime_type.rfind("image/", 0) == 0) {
        item.kind = qai_forge::media::MediaKind::Image;
        ImageUtils::validateImageSize(item.bytes.size());
        ImageUtils::validateImageFormat(item.bytes);
    } else if (item.mime_type.rfind("audio/", 0) == 0) {
        item.kind = qai_forge::media::MediaKind::Audio;
    } else {
        invalidMedia("decision media must be an image or audio data URL");
    }
    return item;
}

qai_forge::media::MediaItem parseSpokenAudio(json& audio) {
    if (!audio.is_object() || !audio.contains("data") ||
        !audio["data"].is_string()) {
        invalidMedia("spoken audio requires string input_audio.data");
    }

    std::string encoded = std::move(audio["data"].get_ref<std::string&>());
    audio.erase("data");
    qai_forge::media::MediaItem item;
    item.kind = qai_forge::media::MediaKind::Audio;

    if (encoded.rfind("data:", 0) == 0) {
        item.mime_type = takeDataUrlMimeAndPayload(
            encoded, "spoken audio data URL must be base64 encoded");
        if (item.mime_type.rfind("audio/", 0) != 0) {
            invalidMedia("spoken audio data URL must use an audio MIME type");
        }
    } else {
        const std::string format = audio.contains("format") &&
                audio["format"].is_string()
            ? audio["format"].get<std::string>()
            : std::string();
        item.mime_type = format == "mp3" ? "audio/mpeg" : "audio/wav";
    }

    stripWhitespace(encoded);
    item.bytes = qai_forge::audio::AudioUtils::strictBase64Decode(
        encoded);
    if (item.bytes.empty()) {
        invalidMedia("spoken audio decoded to empty binary data");
    }
    return item;
}

void normalizeCriteria(qai_forge::DecisionQuestion& question) {
    using qai_forge::DecisionQuestionType;
    json& descriptions = question.option_descriptions;

    switch (question.type) {
        case DecisionQuestionType::Choice: {
            if (descriptions.is_null() ||
                (descriptions.is_object() && descriptions.empty())) {
                if (question.options.empty()) {
                    invalidRequest("questions." + question.name +
                                   ".criteria must be a non-empty object for choice");
                }
                json criteria = json::object();
                for (const auto& key : question.options) {
                    criteria[key] = nullptr;
                }
                descriptions = std::move(criteria);
            } else if (!descriptions.is_object() || descriptions.empty()) {
                invalidRequest("questions." + question.name +
                               ".criteria must be a non-empty object for choice");
            }
            return;
        }
        case DecisionQuestionType::Score: {
            if (descriptions.is_null()) {
                if (question.options.size() < 2 || question.options.size() > 10) {
                    invalidRequest("questions." + question.name +
                                   ".criteria must be an array of 2 to 10 levels for score");
                }
                json criteria = json::array();
                for (const auto& option : question.options) {
                    criteria.push_back(option);
                }
                descriptions = std::move(criteria);
            }
            if (!descriptions.is_array() || descriptions.size() < 2 ||
                descriptions.size() > 10) {
                invalidRequest("questions." + question.name +
                               ".criteria must be an array of 2 to 10 levels for score");
            }
            return;
        }
        case DecisionQuestionType::Noul: {
            if (!descriptions.is_null()) {
                if (!descriptions.is_object()) {
                    invalidRequest("questions." + question.name +
                                   ".criteria must be an object for noul");
                }
                return;
            }
            if (question.options.empty()) return;

            json criteria = json::object();
            for (const auto& option : question.options) {
                criteria[option] = nullptr;
            }
            descriptions = std::move(criteria);
            return;
        }
    }
    invalidRequest("questions." + question.name + ".type is invalid");
}

const char* questionTypeName(qai_forge::DecisionQuestionType type) {
    switch (type) {
        case qai_forge::DecisionQuestionType::Choice: return "choice";
        case qai_forge::DecisionQuestionType::Score: return "score";
        case qai_forge::DecisionQuestionType::Noul: return "noul";
    }
    return "";
}

}

DecisionInferenceRequest normalizeDecisionRequest(
    qai_forge::DecisionRequest request) {
    if (request.model.empty()) {
        invalidRequest("'model' is required and must be a non-empty string");
    }
    if (request.questions.empty()) {
        invalidRequest("'questions' is required and must be a non-empty object");
    }
    if (request.media_urls.size() >
        qai_forge::llamacpp_decision::kDecisionMaxImages) {
        invalidMedia("too many images, the maximum is " +
                     std::to_string(qai_forge::llamacpp_decision::kDecisionMaxImages));
    }

    DecisionInferenceRequest normalized;
    normalized.request = std::move(request);

    std::set<std::string> question_names;
    for (auto& question : normalized.request.questions) {
        if (question.name.empty() || !question_names.insert(question.name).second) {
            invalidRequest("decision question names must be non-empty and unique");
        }
        if (questionTypeName(question.type)[0] == '\0') {
            invalidRequest("questions." + question.name + ".type is invalid");
        }
        // The worker validates instruction requirements against the loaded model.
        normalizeCriteria(question);
    }

    normalized.media.reserve(normalized.request.media_urls.size() +
                             normalized.request.questions.size());
    normalized.media_indices.reserve(normalized.request.media_urls.size());
    for (auto& url : normalized.request.media_urls) {
        normalized.media_indices.push_back(normalized.media.size());
        normalized.media.push_back(parseTopLevelMedia(url));
        std::string{}.swap(url);
    }
    normalized.request.media_urls.clear();

    for (auto& question : normalized.request.questions) {
        if (!question.instructions.is_object() ||
            question.instructions.value("type", std::string()) != "input_audio") {
            continue;
        }
        if (!question.instructions.contains("input_audio") ||
            !question.instructions["input_audio"].is_object()) {
            invalidMedia("input_audio must be an object");
        }
        auto& audio = question.instructions["input_audio"];
        normalized.media.push_back(parseSpokenAudio(audio));
        audio["media_index"] = normalized.media.size() - 1;
    }

    return normalized;
}

