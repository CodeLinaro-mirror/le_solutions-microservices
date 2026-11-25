// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

// ─────────────────────────────────────────────────────────────────────────────
// qai_forge_c_api.cpp — Flat C API Implementation
//
// Bridges the stable C ABI to QaiForge (the unified inference facade).
// Compiled into libqai_forge.so — no separate library needed.
//
// Memory contract:
//   - response_json_out and error_out are heap-allocated (malloc).
//     Callers must free them with qai_forge_free_string().
//   - chunk_json passed to the streaming callback is stack-allocated.
//     Callers must NOT free it; copy if needed beyond the callback scope.
// ─────────────────────────────────────────────────────────────────────────────

#include "qai_forge/c_api/qai_forge_c_api.h"
#include "qai_forge/QaiForge.h"
#include "qai_forge/InternalDTOs.h"
#include "qai_forge/errors/ErrorCodeMapping.h"
#include "qai_forge/managers/ModelConfigManager.h"
#include <nlohmann/json.hpp>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <mutex>

using json = nlohmann::ordered_json;

// ─────────────────────────────────────────────────────────────────────────────
// Internal helpers
// ─────────────────────────────────────────────────────────────────────────────

// Heap-allocate a copy of a std::string as a C string.
static char* alloc_str(const std::string& s) {
    char* p = static_cast<char*>(malloc(s.size() + 1));
    if (p) memcpy(p, s.c_str(), s.size() + 1);
    return p;
}

static std::string generate_turn_id() {
    static std::atomic<uint64_t> next_id{1};
    return "c_api_turn_" + std::to_string(next_id.fetch_add(1));
}

static qai_forge::GenerateOptions make_generate_options(
    const CreateChatCompletionRequest& request) {
    qai_forge::GenerateOptions options;
    const std::string turn_id = generate_turn_id();
    options.response_id = turn_id;
    options.session_id = request.user.value_or(turn_id);
    if (request.user.has_value() && !request.user->empty() &&
        request.messages.is_array() && !request.messages.empty()) {
        qai_forge::ConversationReference reference;
        reference.namespace_id = "qai_forge.c_api";
        reference.conversation_id = request.user.value();
        reference.turn_id = turn_id;
        reference.parent_policy =
            qai_forge::ConversationParentPolicy::Latest;
        options.conversation = std::move(reference);
    }
    return options;
}

struct StreamCompletion {
    std::mutex mutex;
    std::condition_variable cv;
    bool done = false;
    int status = 0;
    std::string error;
};

// Serialize a StandardResponse to a JSON string.
static std::string serialize_response(const StandardResponse& resp) {
    json j;
    j["id"]               = resp.id;
    j["model"]            = resp.model;
    j["content"]          = resp.content.value_or("");
    j["finish_reason"]    = resp.finish_reason;
    j["prompt_tokens"]    = resp.prompt_tokens;
    j["completion_tokens"] = resp.completion_tokens;
    j["total_tokens"]     = resp.total_tokens;
    if (resp.reasoning_content.has_value())
        j["reasoning_content"] = resp.reasoning_content.value();
    if (resp.tool_calls.has_value() && !resp.tool_calls.value().empty())
        j["tool_calls"] = resp.tool_calls.value();
    return j.dump();
}

// Serialize a StreamChunk to a JSON string.
static std::string serialize_chunk(const StreamChunk& chunk) {
    json j;
    j["id"]    = chunk.id;
    j["model"] = chunk.model;
    if (chunk.content_delta.has_value())
        j["content_delta"] = chunk.content_delta.value();
    if (chunk.reasoning_content.has_value())
        j["reasoning_delta"] = chunk.reasoning_content.value();
    if (chunk.finish_reason.has_value())
        j["finish_reason"] = chunk.finish_reason.value();
    if (chunk.role.has_value())
        j["role"] = chunk.role.value();
    return j.dump();
}

// Serialize a TensorInferenceResponse to a JSON string.
static std::string serialize_tensor_response(const TensorInferenceResponse& resp) {
    json j;
    j["id"]         = resp.request_id;
    j["model_name"] = resp.model;
    json outputs = json::array();
    for (const auto& out : resp.outputs) {
        json o;
        o["name"]     = out.name;
        o["datatype"] = tensorDataTypeToString(out.dtype);
        json shape = json::array();
        for (auto d : out.shape) shape.push_back(d);
        o["shape"] = shape;
        // Encode raw bytes as base64 or array — use array for simplicity
        json data = json::array();
        const uint8_t* bytes = out.bytes();
        for (size_t i = 0; i < out.size(); ++i) data.push_back(bytes[i]);
        o["data"] = data;
        outputs.push_back(o);
    }
    j["outputs"] = outputs;
    return j.dump();
}

static std::string serialize_embedding_response(
    const qai_forge::EmbeddingResponse& response) {
    json j;
    j["model"] = response.model;
    j["prompt_tokens"] = response.prompt_tokens;
    j["data"] = json::array();
    for (const auto& result : response.data) {
        j["data"].push_back({
            {"index", result.index},
            {"embedding", result.embedding},
        });
    }
    return j.dump();
}

// ─────────────────────────────────────────────────────────────────────────────
// C API implementation
// ─────────────────────────────────────────────────────────────────────────────
extern "C" {

// ── Generative AI ─────────────────────────────────────────────────────────────

int qai_forge_generate(const char*  request_json,
                       char**       response_json_out,
                       char**       error_out) {
    if (error_out)         *error_out         = nullptr;
    if (response_json_out) *response_json_out = nullptr;

    if (!request_json) {
        if (error_out) *error_out = alloc_str("request_json must not be NULL");
        return -1;
    }

    try {
        json j = json::parse(request_json);
        auto req = CreateChatCompletionRequest::from_json(j);

        qai_forge::GenerateOptions opts = make_generate_options(req);

        StandardResponse resp =
            qai_forge::QaiForge::getInstance().generate(req, opts);

        if (response_json_out)
            *response_json_out = alloc_str(serialize_response(resp));
        return 0;

    } catch (const GenAIException& e) {
        if (error_out) *error_out = alloc_str(e.message);
        return qai_forge::errors::httpStatusFor(e.code);
    } catch (const std::exception& e) {
        if (error_out) *error_out = alloc_str(e.what());
        return -1;
    } catch (...) {
        if (error_out) *error_out = alloc_str("Unknown error in qai_forge_generate");
        return -1;
    }
}

int qai_forge_generate_stream(const char*           request_json,
                               qai_forge_stream_cb_t callback,
                               void*                 user_data,
                               char**                error_out) {
    if (error_out) *error_out = nullptr;

    if (!request_json) {
        if (error_out) *error_out = alloc_str("request_json must not be NULL");
        return -1;
    }
    if (!callback) {
        if (error_out) *error_out = alloc_str("callback must not be NULL");
        return -1;
    }

    try {
        json j = json::parse(request_json);
        auto req = CreateChatCompletionRequest::from_json(j);

        qai_forge::GenerateOptions opts = make_generate_options(req);
        auto completion = std::make_shared<StreamCompletion>();

        // Use new async API with callbacks
        qai_forge::StreamCallbacks callbacks;

        callbacks.onToken = [callback, user_data](const StreamChunk& chunk) {
            // chunk_json is stack-allocated — valid only during this call
            std::string s = serialize_chunk(chunk);
            callback(s.c_str(), user_data);
        };

        callbacks.onComplete = [completion](const StandardResponse&) {
            std::lock_guard<std::mutex> lock(completion->mutex);
            completion->done = true;
            completion->cv.notify_one();
        };
        callbacks.onError = [completion](const GenAIException& error) {
            std::lock_guard<std::mutex> lock(completion->mutex);
            completion->status = qai_forge::errors::httpStatusFor(error.code);
            completion->error = error.message;
            completion->done = true;
            completion->cv.notify_one();
        };
        callbacks.onCancelled = [completion]() {
            std::lock_guard<std::mutex> lock(completion->mutex);
            completion->status = -1;
            completion->error = "Request cancelled";
            completion->done = true;
            completion->cv.notify_one();
        };

        qai_forge::QaiForge::getInstance().generateStream(
            req,
            std::move(callbacks),
            opts);

        std::unique_lock<std::mutex> lock(completion->mutex);
        completion->cv.wait(lock, [completion]() { return completion->done; });
        if (completion->status != 0) {
            if (error_out) {
                *error_out = alloc_str(completion->error);
            }
            return completion->status;
        }
        return 0;

    } catch (const GenAIException& e) {
        if (error_out) *error_out = alloc_str(e.message);
        return qai_forge::errors::httpStatusFor(e.code);
    } catch (const std::exception& e) {
        if (error_out) *error_out = alloc_str(e.what());
        return -1;
    } catch (...) {
        if (error_out) *error_out = alloc_str("Unknown error in qai_forge_generate_stream");
        return -1;
    }
}

// ── Predictive AI ─────────────────────────────────────────────────────────────

int qai_forge_infer(const char*  request_json,
                    char**       response_json_out,
                    char**       error_out) {
    if (error_out)         *error_out         = nullptr;
    if (response_json_out) *response_json_out = nullptr;

    if (!request_json) {
        if (error_out) *error_out = alloc_str("request_json must not be NULL");
        return -1;
    }

    try {
        json j = json::parse(request_json);

        TensorInferenceRequest req;
        req.model      = j.value("model", "");
        req.request_id = j.value("id", "");
        if (j.contains("priority") && j["priority"].is_string())
            req.priority = qai_forge::runtimePriorityFromString(j["priority"].get<std::string>());

        if (j.contains("inputs") && j["inputs"].is_array()) {
            for (const auto& inp : j["inputs"]) {
                InputTensor tensor;
                tensor.name  = inp.value("name", "");
                tensor.dtype = tensorDataTypeFromString(inp.value("datatype", "FP32"));
                if (inp.contains("shape") && inp["shape"].is_array()) {
                    for (auto d : inp["shape"]) tensor.shape.push_back(d.get<int64_t>());
                }
                if (inp.contains("data") && inp["data"].is_array()) {
                    tensor.data.reserve(inp["data"].size());
                    for (auto b : inp["data"]) tensor.data.push_back(b.get<uint8_t>());
                }
                req.inputs.push_back(std::move(tensor));
            }
        }
        if (j.contains("outputs") && j["outputs"].is_array()) {
            for (const auto& o : j["outputs"]) {
                req.output_names.push_back(o.get<std::string>());
            }
        }

        TensorInferenceResponse resp =
            qai_forge::QaiForge::getInstance().infer(std::move(req));

        if (response_json_out)
            *response_json_out = alloc_str(serialize_tensor_response(resp));
        return 0;

    } catch (const GenAIException& e) {
        if (error_out) *error_out = alloc_str(e.message);
        return qai_forge::errors::httpStatusFor(e.code);
    } catch (const std::exception& e) {
        if (error_out) *error_out = alloc_str(e.what());
        return -1;
    } catch (...) {
        if (error_out) *error_out = alloc_str("Unknown error in qai_forge_infer");
        return -1;
    }
}

// ── Embeddings ────────────────────────────────────────────────────────────────

int qai_forge_embed(const char* request_json,
                    char** response_json_out,
                    char** error_out) {
    if (error_out) *error_out = nullptr;
    if (response_json_out) *response_json_out = nullptr;
    if (!request_json) {
        if (error_out) *error_out = alloc_str("request_json must not be NULL");
        return -1;
    }

    try {
        const json j = json::parse(request_json);
        qai_forge::EmbeddingRequest request;
        request.model = j.value("model", "");
        request.request_id = j.value("request_id", j.value("id", ""));
        if (j.contains("dimensions") && !j["dimensions"].is_null()) {
            request.dimensions = j["dimensions"].get<int>();
        }
        if (j.contains("task") && !j["task"].is_null()) {
            request.task = j["task"].get<std::string>();
        }
        if (j.contains("priority") && j["priority"].is_string()) {
            request.priority = qai_forge::runtimePriorityFromString(
                j["priority"].get<std::string>());
        }

        if (j.contains("inputs") && j["inputs"].is_array()) {
            for (const auto& input_json : j["inputs"]) {
                qai_forge::EmbeddingInput input;
                if (input_json.contains("content") &&
                    input_json["content"].is_array()) {
                    for (const auto& part_json : input_json["content"]) {
                        qai_forge::EmbeddingContentPart part;
                        part.type = part_json.value("type", "");
                        if (part_json.contains("text") &&
                            !part_json["text"].is_null()) {
                            part.text = part_json["text"].get<std::string>();
                        }
                        if (part_json.contains("image_url") &&
                            !part_json["image_url"].is_null()) {
                            if (part_json["image_url"].is_string()) {
                                part.image_url =
                                    part_json["image_url"].get<std::string>();
                            } else if (part_json["image_url"].is_object()) {
                                part.image_url =
                                    part_json["image_url"].value("url", "");
                            }
                        }
                        input.content.push_back(std::move(part));
                    }
                }
                request.inputs.push_back(std::move(input));
            }
        }

        if (j.contains("raw_images") && j["raw_images"].is_array()) {
            for (const auto& image_json : j["raw_images"]) {
                std::vector<std::uint8_t> image;
                for (const auto& byte : image_json) {
                    image.push_back(byte.get<std::uint8_t>());
                }
                request.raw_images.push_back(std::move(image));
            }
        }

        const auto response =
            qai_forge::QaiForge::getInstance().embed(request);
        if (response_json_out) {
            *response_json_out =
                alloc_str(serialize_embedding_response(response));
        }
        return 0;
    } catch (const GenAIException& error) {
        if (error_out) *error_out = alloc_str(error.message);
        return qai_forge::errors::httpStatusFor(error.code);
    } catch (const std::exception& error) {
        if (error_out) *error_out = alloc_str(error.what());
        return -1;
    } catch (...) {
        if (error_out) {
            *error_out = alloc_str("Unknown error in qai_forge_embed");
        }
        return -1;
    }
}

// ── Lifecycle ─────────────────────────────────────────────────────────────────

void qai_forge_start(void) {
    qai_forge::QaiForge::getInstance().start();
}

void qai_forge_scan_models(void) {
    ModelConfigManager::getInstance().scanModelBundles();
}

void qai_forge_shutdown(int force) {
    qai_forge::QaiForge::getInstance().shutdown(force != 0);
}

int qai_forge_cancel(const char* response_id) {
    if (!response_id) return 0;
    return qai_forge::QaiForge::getInstance().cancel(response_id) ? 1 : 0;
}

int qai_forge_release_conversation(const char* user) {
    if (!user || user[0] == '\0') {
        return 0;
    }
    return qai_forge::QaiForge::getInstance().releaseConversation(
        "qai_forge.c_api", user) ? 1 : 0;
}

// ── Memory management ─────────────────────────────────────────────────────────

void qai_forge_free_string(char* str) {
    free(str);
}

const char* qai_forge_version(void) {
    return "1.0.0";
}

// ── Capability discovery ──────────────────────────────────────────────────────

const char* qai_forge_supported_runtimes(void) {
    // Computed once — the QAI_FORGE_BUILD_* flags this .so was compiled
    // with never change for the lifetime of the process, so a static
    // cached string is safe and matches qai_forge_version()'s no-free
    // lifetime contract.
    static const std::string cached =
        qai_forge::QaiForge::getInstance().supportedRuntimes();
    return cached.c_str();
}

} // extern "C"
