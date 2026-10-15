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

#include <cstring>
#include <limits>
#include <optional>
#include <string>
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

    // ── input: non-empty string, or non-empty array of non-empty strings ─────
    std::vector<std::string> texts;
    if (!body.contains("input")) {
        callback(detailResp("Field 'input' is required",
                            k422UnprocessableEntity));
        return;
    }
    const json& input = body["input"];
    if (input.is_string()) {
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
    qai_forge::EmbeddingRequest request;
    request.model = model;
    request.dimensions = dimensions;
    request.request_id = drogon::utils::getUuid();
    for (const auto& text : texts) {
        qai_forge::EmbeddingContentPart part;
        part.type = "text";
        part.text = text;
        qai_forge::EmbeddingInput embedding_input;
        embedding_input.content.push_back(std::move(part));
        request.inputs.push_back(std::move(embedding_input));
    }

    try {
        const qai_forge::EmbeddingResponse response =
            qai_forge::QaiForge::getInstance().embed(request);

        json data = json::array();
        for (const auto& result : response.data) {
            json item = {{"object", "embedding"}, {"index", result.index}};
            if (encoding_format == "base64") {
                item["embedding"] = toBase64(result.embedding);
            } else {
                item["embedding"] = result.embedding;
            }
            data.push_back(std::move(item));
        }

        callback(jsonResp({
            {"object", "list"},
            {"data", std::move(data)},
            {"model", response.model.empty() ? model : response.model},
            {"usage", {{"prompt_tokens", response.prompt_tokens},
                       {"total_tokens", response.prompt_tokens}}},
        }));
    } catch (const GenAIException& e) {
        callback(common::errors::makeErrorResponse(e));
    } catch (const std::exception& e) {
        callback(detailResp(std::string("Internal error: ") + e.what(),
                            k500InternalServerError));
    }
}
