// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

// ─────────────────────────────────────────────────────────────────────────────
// EmbeddingsController — Implementation (see header for the wire contract)
// ─────────────────────────────────────────────────────────────────────────────

#include "controllers/EmbeddingsController.h"
#include "errors/HttpErrorFormatter.h"

#include <qai_forge/QaiForge.h>
#include "qai_forge/managers/ModelConfigManager.h"

#include <drogon/HttpResponse.h>
#include <drogon/utils/Utilities.h>
#include <nlohmann/json.hpp>
#include <trantor/net/EventLoop.h>

#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <thread>
#include <vector>

// ModelConfigManager.h declares `using json = nlohmann::ordered_json`.

namespace {

HttpResponsePtr jsonResp(const json& body, HttpStatusCode code = k200OK) {
    auto resp = HttpResponse::newHttpResponse();
    resp->setStatusCode(code);
    resp->setContentTypeCode(CT_APPLICATION_JSON);
    resp->setBody(body.dump());
    return resp;
}

HttpResponsePtr detailResp(const std::string& detail, HttpStatusCode code) {
    return jsonResp({{"detail", detail}}, code);
}

// Embedding models currently installed, in discovery order.
std::vector<std::string> embeddingModelIds() {
    std::vector<std::string> ids;
    for (const auto& m : ModelConfigManager::getInstance().getAvailableModels()) {
        if (m.model_type == "embedding") ids.push_back(m.id);
    }
    return ids;
}

std::string joinIds(const std::vector<std::string>& ids) {
    std::string out = "[";
    for (size_t i = 0; i < ids.size(); ++i) {
        if (i) out += ", ";
        out += ids[i];
    }
    return out + "]";
}

// Packs a float vector as little-endian float32 bytes, base64-encoded, matching
// the OpenAI `encoding_format: "base64"` contract. The target is little-endian
// (aarch64), so the in-memory representation is already the wire format.
std::string toBase64(const std::vector<float>& values) {
    std::string bytes(values.size() * sizeof(float), '\0');
    if (!values.empty()) {
        std::memcpy(bytes.data(), values.data(), bytes.size());
    }
    return drogon::utils::base64Encode(
        reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size());
}

}  // namespace

// ─────────────────────────────────────────────────────────────────────────────
// GET /v1/ping
// ─────────────────────────────────────────────────────────────────────────────
void EmbeddingsController::ping(
    const HttpRequestPtr& /*req*/,
    std::function<void(const HttpResponsePtr&)>&& callback) {
    callback(jsonResp({{"status", "ok"}}));
}

// ─────────────────────────────────────────────────────────────────────────────
// POST /v1/embeddings
// ─────────────────────────────────────────────────────────────────────────────
void EmbeddingsController::createEmbeddings(
    const HttpRequestPtr& req,
    std::function<void(const HttpResponsePtr&)>&& callback) {
    json body;
    try {
        body = json::parse(req->getBody());
    } catch (const std::exception& e) {
        callback(detailResp(std::string("Invalid JSON body: ") + e.what(),
                            k422UnprocessableEntity));
        return;
    }
    if (!body.is_object()) {
        callback(detailResp("Request body must be a JSON object",
                            k422UnprocessableEntity));
        return;
    }

    // ── input: non-empty text or structured text/image content ──────────────
    std::vector<std::string> texts;
    qai_forge::EmbeddingRequest request;
    const bool structured = body.contains("input") &&
        (body["input"].is_object() ||
         (body["input"].is_array() && !body["input"].empty() &&
          body["input"].front().is_object()));

    if (!body.contains("input")) {
        callback(detailResp("Field 'input' is required",
                            k422UnprocessableEntity));
        return;
    }
    const json& input = body["input"];
    if (structured) {
        try {
            const json items = input.is_object() ? json::array({input}) : input;

            if (items.size() > 32) {
                throw std::invalid_argument("Joint batch limit is 32 inputs");
            }

            std::size_t total_bytes = 0;

            for (const auto& item : items) {
                const auto& content = item.at("content");

                if (!content.is_array() || content.empty() || content.size() > 2) {
                    throw std::invalid_argument("Joint content requires text or an image, with at most one of each");
                }

                qai_forge::EmbeddingInput logical;
                int texts_count = 0, images_count = 0;

                for (const auto& value : content) {
                    qai_forge::EmbeddingContentPart part;
                    part.type = value.at("type").get<std::string>();

                    if (part.type == "text") {
                        part.text = value.at("text").get<std::string>();

                        if (++texts_count > 1 || part.text->empty() || part.text->size() > 32768) {
                            throw std::invalid_argument("Invalid joint text");
                        }
                    } else if (part.type == "image_url") {
                        if (++images_count > 1) {
                            throw std::invalid_argument("Only one image per input");
                        }

                        const auto url = value.at("image_url").at("url").get<std::string>();
                        const std::string png = "data:image/png;base64,";
                        const std::string jpeg = "data:image/jpeg;base64,";
                        const auto prefix = url.compare(0, png.size(), png) == 0 ? png :
                            url.compare(0, jpeg.size(), jpeg) == 0 ? jpeg : std::string{};

                        if (prefix.empty()) {
                            throw std::invalid_argument("Images must be PNG/JPEG base64 data URLs");
                        }

                        const auto encoded = url.substr(prefix.size());

                        if (encoded.empty() || encoded.size() > 11184812 || encoded.size() % 4 ||
                            encoded.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=") != std::string::npos) {
                            throw std::invalid_argument("Invalid image base64");
                        }

                        const auto bytes = drogon::utils::base64Decode(encoded);

                        if (bytes.empty() || bytes.size() > 8u * 1024u * 1024u ||
                            drogon::utils::base64Encode(
                                reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size()) != encoded) {
                            throw std::invalid_argument("Invalid or oversized image base64");
                        }

                        total_bytes += bytes.size();

                        if (total_bytes > 32u * 1024u * 1024u) {
                            throw std::invalid_argument("Image batch exceeds 32 MiB");
                        }

                        part.image_url = "raw_image://" + std::to_string(request.raw_images.size());
                        request.raw_images.emplace_back(bytes.begin(), bytes.end());
                    } else {
                        throw std::invalid_argument("Unsupported joint content type");
                    }

                    logical.content.push_back(std::move(part));
                }

                if (texts_count == 0 && images_count == 0) {
                    throw std::invalid_argument("Each input requires text or an image");
                }

                request.inputs.push_back(std::move(logical));
            }
        } catch (const std::exception& e) {
            callback(detailResp(e.what(), k422UnprocessableEntity));
            return;
        }
    } else if (input.is_string()) {
        texts.push_back(input.get<std::string>());
    } else if (input.is_array() && !input.empty()) {
        for (const auto& item : input) {
            if (!item.is_string()) {
                callback(detailResp(
                    "Field 'input' must be a string or a list of strings",
                    k422UnprocessableEntity));
                return;
            }
            texts.push_back(item.get<std::string>());
        }
    } else {
        callback(detailResp(
            "Field 'input' must be a non-empty string or list of strings",
            k422UnprocessableEntity));
        return;
    }
    for (const auto& text : texts) {
        if (text.empty()) {
            callback(detailResp("Input strings must not be empty",
                                k422UnprocessableEntity));
            return;
        }
    }

    // ── encoding_format: "float" (default) | "base64" ───────────────────────
    std::string encoding_format = "float";
    if (body.contains("encoding_format") && !body["encoding_format"].is_null()) {
        const json& fmt = body["encoding_format"];
        if (!fmt.is_string() ||
            (fmt.get<std::string>() != "float" &&
             fmt.get<std::string>() != "base64")) {
            callback(detailResp(
                "Field 'encoding_format' must be 'float' or 'base64'",
                k422UnprocessableEntity));
            return;
        }
        encoding_format = fmt.get<std::string>();
    }

    // ── dimensions: positive integer ─────────────────────────────────────────
    std::optional<int> dimensions;
    if (body.contains("dimensions") && !body["dimensions"].is_null()) {
        const json& dims = body["dimensions"];
        if (!dims.is_number_integer() || dims < 1 ||
            dims > std::numeric_limits<int>::max()) {
            callback(detailResp(
                "Field 'dimensions' must be a positive integer",
                k422UnprocessableEntity));
            return;
        }
        dimensions = dims.get<int>();
    }

    // ── model: optional; defaults to the first installed embedding model ─────
    const std::vector<std::string> available = embeddingModelIds();
    std::string model;
    if (body.contains("model") && !body["model"].is_null()) {
        if (!body["model"].is_string()) {
            callback(detailResp("Field 'model' must be a string",
                                k422UnprocessableEntity));
            return;
        }
        model = body["model"].get<std::string>();
    } else if (!available.empty()) {
        model = available.front();
    }
    bool known = false;
    for (const auto& id : available) known = known || id == model;
    if (!known) {
        callback(detailResp("Model '" + model + "' is not supported. "
                            "Available models: " + joinIds(available),
                            k400BadRequest));
        return;
    }

    // ── Forward to qai-forge ─────────────────────────────────────────────────
    request.model = model;
    request.dimensions = dimensions;
    request.request_id = drogon::utils::getUuid();
    // Optional scheduling priority (low|normal|high|critical), same
    // vocabulary as the chat and OIP infer routes; absent/unknown = normal.
    if (body.contains("priority") && body["priority"].is_string()) {
        request.priority = qai_forge::runtimePriorityFromString(
            body["priority"].get<std::string>());
    }
    for (const auto& text : texts) {
        qai_forge::EmbeddingContentPart part;
        part.type = "text";
        part.text = text;
        qai_forge::EmbeddingInput embedding_input;
        embedding_input.content.push_back(std::move(part));
        request.inputs.push_back(std::move(embedding_input));
    }

    // Run embed() on a background thread: it blocks for the full inference
    // duration, which would otherwise pin one of the few Drogon IO threads.
    auto* loop = trantor::EventLoop::getEventLoopOfCurrentThread();
    std::thread([request = std::move(request), encoding_format, model,
                 loop, callback]() mutable {
        HttpResponsePtr response;
        try {
            const qai_forge::EmbeddingResponse result =
                qai_forge::QaiForge::getInstance().embed(request);

            json data = json::array();
            for (const auto& item_result : result.data) {
                json item = {{"object", "embedding"}, {"index", item_result.index}};
                if (encoding_format == "base64") {
                    item["embedding"] = toBase64(item_result.embedding);
                } else {
                    item["embedding"] = item_result.embedding;
                }
                data.push_back(std::move(item));
            }

            response = jsonResp({
                {"object", "list"},
                {"data", std::move(data)},
                {"model", result.model.empty() ? model : result.model},
                {"usage", {{"prompt_tokens", result.prompt_tokens},
                           {"total_tokens", result.prompt_tokens}}},
            });
        } catch (const GenAIException& e) {
            response = common::errors::makeErrorResponse(e);
        } catch (const std::exception& e) {
            response = detailResp(std::string("Internal error: ") + e.what(),
                                   k500InternalServerError);
        }
        loop->queueInLoop([callback, response]() { callback(response); });
    }).detach();
}
