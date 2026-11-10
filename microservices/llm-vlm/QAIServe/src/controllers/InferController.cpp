// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

// ─────────────────────────────────────────────────────────────────────────────
// InferController — OIP v2 Inference Endpoints
//
// Handles:
//   POST /v2/models/{model}/infer           — Predictive AI (JSON + binary ext)
//   POST /v2/models/{model}/generate        — Generative AI blocking
//   POST /v2/models/{model}/generate_stream — Generative AI SSE streaming
//   GET  /v2/health/ready
//   GET  /v2/health/live
// ─────────────────────────────────────────────────────────────────────────────

#include "controllers/InferController.h"
#include "errors/HttpErrorFormatter.h"
#include "oip/OipDTOs.h"
#include "oip/OipBinaryParser.h"
#include "oip/MultipartParser.h"
#include "qai_forge/managers/ModelConfigManager.h"
#include "qai_forge/QaiForge.h"
#include "qai_forge/InternalDTOs.h"
#ifdef QAISERVE_ENABLE_POSTPROCESS
#include "qai_forge/extensions/postprocess/PostprocessRegistry.h"
#include "qai_forge/extensions/postprocess/PostprocessConfig.h"
#endif
#include "shm/SharedMemoryManager.h"
#include <drogon/HttpResponse.h>
#include <trantor/net/EventLoop.h>
#include <nlohmann/json.hpp>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <filesystem>
#include <iomanip>
#include <mutex>
#include <random>
#include <sstream>
#include <iostream>
#include <thread>
#include <future>

using json = nlohmann::ordered_json;

// ─────────────────────────────────────────────────────────────────────────────
// Helpers
// ─────────────────────────────────────────────────────────────────────────────

namespace {

HttpResponsePtr makeError(int status, const std::string& message) {
    json body = {{"error", {{"message", message}, {"code", status}}}};
    auto resp = HttpResponse::newHttpResponse();
    resp->setStatusCode(static_cast<HttpStatusCode>(status));
    resp->setContentTypeCode(CT_APPLICATION_JSON);
    resp->setBody(body.dump());
    return resp;
}

// OipBinaryParseError is a distinct wire-protocol parse error, not a
// GenAIException — but still routes through the canonical formatter so its
// envelope shape (type/code/param) matches every other error on this
// endpoint instead of the legacy numeric-"code" shape makeError() produces.
HttpResponsePtr makeParseErrorResponse(const std::string& message) {
    qai_forge::errors::ErrorEnvelope envelope{
        400, "invalid_request_error", "invalid_request", message, std::nullopt};
    auto resp = HttpResponse::newHttpResponse();
    resp->setStatusCode(k400BadRequest);
    resp->setContentTypeCode(CT_APPLICATION_JSON);
    resp->setBody(common::errors::makeErrorBody(envelope).dump());
    return resp;
}

HttpResponsePtr makeJson(const json& body, HttpStatusCode code = k200OK) {
    auto resp = HttpResponse::newHttpResponse();
    resp->setStatusCode(code);
    resp->setContentTypeCode(CT_APPLICATION_JSON);
    resp->setBody(body.dump());
    return resp;
}

std::string generateRequestId() {
    static std::mt19937_64 rng(std::random_device{}());
    static std::mutex rng_mutex;
    std::lock_guard<std::mutex> lock(rng_mutex);
    std::ostringstream oss;
    oss << "infer-" << std::hex << std::setw(16) << std::setfill('0') << rng();
    return oss.str();
}

qai_forge::GenerateOptions makeOipGenerateOptions(
    const OipGenerateRequest& oip_request,
    const CreateChatCompletionRequest& request) {
    qai_forge::GenerateOptions options;
    const std::string turn_id = generateRequestId();
    options.response_id = turn_id;
    options.session_id = request.user.value_or(turn_id);

    if (oip_request.messages.has_value() && request.user.has_value() &&
        !request.user->empty()) {
        qai_forge::ConversationReference reference;
        reference.namespace_id = "qaiserve.oip.generate";
        reference.conversation_id = request.user.value();
        reference.turn_id = turn_id;
        reference.parent_policy =
            qai_forge::ConversationParentPolicy::Latest;
        options.conversation = std::move(reference);
    }
    return options;
}

// ── KFServing v2 data encoding/decoding ──────────────────────────────────────

std::vector<uint8_t> decodeDataArray(const json& data_arr, const std::string& datatype) {
    std::vector<uint8_t> bytes;
    if (datatype == "FP32") {
        bytes.resize(data_arr.size() * 4);
        for (size_t i = 0; i < data_arr.size(); ++i) {
            float v = data_arr[i].get<float>();
            std::memcpy(bytes.data() + i * 4, &v, 4);
        }
    } else if (datatype == "INT32") {
        bytes.resize(data_arr.size() * 4);
        for (size_t i = 0; i < data_arr.size(); ++i) {
            int32_t v = data_arr[i].get<int32_t>();
            std::memcpy(bytes.data() + i * 4, &v, 4);
        }
    } else if (datatype == "INT8") {
        bytes.resize(data_arr.size());
        for (size_t i = 0; i < data_arr.size(); ++i)
            bytes[i] = static_cast<uint8_t>(static_cast<int8_t>(data_arr[i].get<int>()));
    } else if (datatype == "UINT8") {
        bytes.resize(data_arr.size());
        for (size_t i = 0; i < data_arr.size(); ++i)
            bytes[i] = static_cast<uint8_t>(data_arr[i].get<int>());
    } else if (datatype == "INT16" || datatype == "UINT16") {
        bytes.resize(data_arr.size() * 2);
        for (size_t i = 0; i < data_arr.size(); ++i) {
            uint16_t v = static_cast<uint16_t>(data_arr[i].get<int>());
            std::memcpy(bytes.data() + i * 2, &v, 2);
        }
    } else if (datatype == "INT64" || datatype == "UINT64") {
        bytes.resize(data_arr.size() * 8);
        for (size_t i = 0; i < data_arr.size(); ++i) {
            int64_t v = data_arr[i].get<int64_t>();
            std::memcpy(bytes.data() + i * 8, &v, 8);
        }
    } else {
        bytes.resize(data_arr.size());
        for (size_t i = 0; i < data_arr.size(); ++i)
            bytes[i] = static_cast<uint8_t>(data_arr[i].get<int>());
    }
    return bytes;
}

json encodeDataArray(const uint8_t* bytes, size_t size, const std::string& datatype) {
    json arr = json::array();
    if (datatype == "FP32") {
        for (size_t i = 0; i + 3 < size; i += 4) {
            float v; std::memcpy(&v, bytes + i, 4); arr.push_back(v);
        }
    } else if (datatype == "INT32") {
        for (size_t i = 0; i + 3 < size; i += 4) {
            int32_t v; std::memcpy(&v, bytes + i, 4); arr.push_back(v);
        }
    } else if (datatype == "INT8") {
        for (size_t i = 0; i < size; ++i) arr.push_back(static_cast<int8_t>(bytes[i]));
    } else if (datatype == "UINT8") {
        for (size_t i = 0; i < size; ++i) arr.push_back(bytes[i]);
    } else if (datatype == "INT16") {
        for (size_t i = 0; i + 1 < size; i += 2) {
            int16_t v; std::memcpy(&v, bytes + i, 2); arr.push_back(v);
        }
    } else if (datatype == "UINT16") {
        for (size_t i = 0; i + 1 < size; i += 2) {
            uint16_t v; std::memcpy(&v, bytes + i, 2); arr.push_back(v);
        }
    } else {
        for (size_t i = 0; i < size; ++i) arr.push_back(bytes[i]);
    }
    return arr;
}

// Build CreateChatCompletionRequest from OipGenerateRequest
CreateChatCompletionRequest buildChatRequest(
    const OipGenerateRequest& oip_req,
    const std::string& model_name)
{
    CreateChatCompletionRequest req;
    req.model  = model_name;
    req.stream = false;

    const auto& p = oip_req.parameters;
    req.max_completion_tokens = p.max_new_tokens;
    req.temperature           = p.temperature;
    req.top_p                 = p.top_p;
    req.top_k                 = p.top_k;

    if (!p.user.empty()) {
        req.user = p.user;
    }
    if (!p.priority.empty()) {
        req.priority = qai_forge::runtimePriorityFromString(p.priority);
    }

    if (oip_req.messages.has_value()) {
        // Server applies chat template
        req.messages = oip_req.messages.value();
    } else if (oip_req.text_input.has_value()) {
        // Raw prompt — wrap as a single user message
        // The orchestrator will feed it directly without re-applying the template
        req.messages = json::array({
            {{"role", "user"}, {"content", oip_req.text_input.value()}}
        });
        // Signal raw prompt mode via a custom field
        req.raw_prompt = oip_req.text_input.value();
    }

    // Raw compressed image bytes (already in memory from images_shm/images/
    // multipart) pass straight through to the vision preprocessor — no
    // base64 re-encoding, preserving the shm extension's zero-copy benefit.
    req.raw_images = std::move(oip_req.images);

    return req;
}

// Resolves oip_req.image_shm_refs (client shared memory) and appends the
// copied bytes to oip_req.images, so downstream code only ever sees
// oip_req.images regardless of how the image bytes arrived.
// Throws std::runtime_error on malformed/unregistered/disabled shm.
void resolveShmImageRefs(OipGenerateRequest& oip_req) {
    if (oip_req.image_shm_refs.empty()) return;
    if (!SharedMemoryManager::getInstance().allowClientShm()) {
        throw std::runtime_error(
            "Client shared memory is disabled on this server "
            "(set QAISERVE_ALLOW_CLIENT_SHM=1 to enable).");
    }
    for (const auto& ref : oip_req.image_shm_refs) {
        try {
            auto region = SharedMemoryManager::getInstance().getRegion(
                ref.region, ref.offset, ref.byte_size);
            const uint8_t* ptr = static_cast<const uint8_t*>(region->mapped_addr) + ref.offset;
            oip_req.images.emplace_back(ptr, ptr + ref.byte_size);
        } catch (const std::exception& e) {
            throw std::runtime_error(
                "Shared memory region '" + ref.region + "': " + std::string(e.what()));
        }
    }
}

// Parse request body (JSON or binary extension) into a TensorInferenceRequest.
//
// Zero-copy where the wire format allows it: binary-extension tensors and
// client-shm tensors are NOT copied — the returned InputTensors borrow the
// HTTP request body / the mapped shm region (kept alive via view_owner).
// Only JSON `data` arrays are decoded into owned storage.
//
// If `requested_outputs` is non-null, the parsed request's requested outputs
// (including any shared_memory_region directives) are copied out through it
// — callers that care about output-side shm (InferController::infer) pass a
// pointer; callers that don't (inferPostprocess) leave it null.
// Throws OipBinaryParseError on malformed input (caller catches).
TensorInferenceRequest buildInferRequest(const HttpRequestPtr& req, const std::string& model_name,
                                          std::vector<OipRequestedOutput>* requested_outputs = nullptr) {
    OipInferRequest oip_req;
    const std::string_view body = req->getBody();
    std::string infer_header = req->getHeader("Inference-Header-Content-Length");
    if (OipBinaryParser::isBinaryRequest(infer_header)) {
        size_t header_len = static_cast<size_t>(std::stoul(infer_header));
        oip_req = OipBinaryParser::parse(body, header_len);
    } else {
        oip_req = OipBinaryParser::parseJson(body);
    }

    if (oip_req.inputs.empty()) {
        throw OipBinaryParseError("Missing required field: 'inputs'");
    }

    // Keeps the request (and thus its body) alive for as long as any
    // body-backed tensor view is in use.
    const std::shared_ptr<const void> body_owner = req;

    TensorInferenceRequest request;
    request.model      = model_name;
    request.request_id = oip_req.id.empty() ? generateRequestId() : oip_req.id;
    if (!oip_req.priority.empty()) {
        request.priority = qai_forge::runtimePriorityFromString(oip_req.priority);
    }

    for (auto& inp : oip_req.inputs) {
        InputTensor tensor;
        tensor.name  = inp.name;
        tensor.dtype = tensorDataTypeFromString(inp.datatype);
        tensor.shape = inp.shape;

        if (!inp.shared_memory_region.empty()) {
            if (!SharedMemoryManager::getInstance().allowClientShm()) {
                throw OipBinaryParseError(
                    "Client shared memory is disabled on this server "
                    "(set QAISERVE_ALLOW_CLIENT_SHM=1 to enable).");
            }
            size_t byte_size = OipBinaryParser::datatypeBytes(inp.datatype);
            for (int64_t d : inp.shape) byte_size *= static_cast<size_t>(d);
            try {
                auto region = SharedMemoryManager::getInstance().getRegion(
                    inp.shared_memory_region, inp.shared_memory_offset, byte_size);
                const uint8_t* ptr = static_cast<const uint8_t*>(region->mapped_addr)
                                      + inp.shared_memory_offset;
                // Borrow the mapping; `region` (shared_ptr) keeps it mapped
                // even if the region is unregistered mid-request.
                tensor.setView(ptr, byte_size, std::move(region));
            } catch (const std::exception& e) {
                throw OipBinaryParseError(
                    "Tensor '" + inp.name + "' shared memory error: " + e.what());
            }
        } else if (inp.binary_ptr) {
            tensor.setView(inp.binary_ptr, inp.binary_len, body_owner);
        } else {
            tensor.data = std::move(inp.data);
        }
        request.inputs.push_back(std::move(tensor));
    }
    for (const auto& out : oip_req.outputs) request.output_names.push_back(out.name);
    if (requested_outputs) *requested_outputs = std::move(oip_req.outputs);
    return request;
}

// Build the OIP outputs[] JSON array from a TensorInferenceResponse.
// `requested` carries per-output shm directives from the request (empty by
// default — callers with no requested-output concept, e.g. inferPostprocess's
// include_raw echo, get plain JSON data arrays for every output).
// Throws OipBinaryParseError if a requested output's shared_memory_region is
// disabled/not registered/too small.
json buildRawOutputsJson(const TensorInferenceResponse& result,
                          const std::vector<OipRequestedOutput>& requested = {}) {
    json outputs_json = json::array();
    for (const auto& out : result.outputs) {
        std::string dt = tensorDataTypeToString(out.dtype);
        json shape_arr = json::array();
        for (auto d : out.shape) shape_arr.push_back(d);

        const OipRequestedOutput* shm_out = nullptr;
        for (const auto& r : requested) {
            if (r.name == out.name && !r.shared_memory_region.empty()) {
                shm_out = &r;
                break;
            }
        }

        json entry = {{"name", out.name}, {"datatype", dt}, {"shape", shape_arr}};
        if (shm_out) {
            if (!SharedMemoryManager::getInstance().allowClientShm()) {
                throw OipBinaryParseError(
                    "Client shared memory is disabled on this server "
                    "(set QAISERVE_ALLOW_CLIENT_SHM=1 to enable).");
            }
            try {
                auto region = SharedMemoryManager::getInstance().getRegion(
                    shm_out->shared_memory_region, shm_out->shared_memory_offset, out.size());
                uint8_t* ptr = static_cast<uint8_t*>(const_cast<void*>(region->mapped_addr))
                                + shm_out->shared_memory_offset;
                std::memcpy(ptr, out.bytes(), out.size());
            } catch (const std::exception& e) {
                throw OipBinaryParseError(
                    "Output '" + out.name + "' shared memory error: " + e.what());
            }
            entry["parameters"] = {
                {"shared_memory_region", shm_out->shared_memory_region},
                {"shared_memory_offset", shm_out->shared_memory_offset},
            };
        } else {
            entry["data"] = encodeDataArray(out.bytes(), out.size(), dt);
        }
        outputs_json.push_back(std::move(entry));
    }
    return outputs_json;
}

// Parse an integer query param, failing closed to default_val on missing or
// malformed input (never throws).
int parseIntParam(const HttpRequestPtr& req, const std::string& key, int default_val) {
    std::string v = req->getParameter(key);
    if (v.empty()) return default_val;
    try {
        return std::stoi(v);
    } catch (const std::exception&) {
        return default_val;
    }
}

// Resolves the model's labels file path — expected to sit alongside the
// model file itself, i.e. in the same directory as ModelConfig::config_file
// (e.g. config_file=/mnt/work/models/abc/abc.tflite -> labels.txt at
// /mnt/work/models/abc/labels.txt). Empty if config_file is empty.
std::string resolveLabelsPath(const ModelConfig& model_cfg) {
    if (model_cfg.config_file.empty()) return "";
    return (std::filesystem::path(model_cfg.config_file).parent_path() / "labels.txt").string();
}

} // namespace

// ─────────────────────────────────────────────────────────────────────────────
// POST /v2/models/{model}/infer — Predictive AI
// ─────────────────────────────────────────────────────────────────────────────
void InferController::infer(
    const HttpRequestPtr& req,
    std::function<void(const HttpResponsePtr&)>&& callback,
    const std::string& model_name)
{
    // Validate model type
    auto& cfg = ModelConfigManager::getInstance();
    // Component fragments are not independently callable; treat as not-found.
    if (!cfg.validateModel(model_name) || cfg.isComponentModel(model_name)) {
        callback(makeError(404, "Model '" + model_name + "' not found."));
        return;
    }
    if (cfg.getModelType(model_name) != "predictive") {
        callback(makeError(400,
            "Model '" + model_name + "' is a generative model. "
            "Use POST /v2/models/" + model_name + "/generate instead."));
        return;
    }

    // Parse request — JSON or binary extension
    TensorInferenceRequest request;
    std::vector<OipRequestedOutput> requested_outputs;
    try {
        request = buildInferRequest(req, model_name, &requested_outputs);
    } catch (const OipBinaryParseError& e) {
        callback(makeParseErrorResponse(std::string("Request parse error: ") + e.what()));
        return;
    }

    // Route to QaiForge::infer (predictive AI) on a background thread.
    // infer() runs synchronously and can block for seconds on first-load
    // (DSP model load) or during inference — running it directly on this
    // Drogon IO thread would stall that thread's event loop, starving the
    // socket reads of any other in-flight request pinned to the same loop
    // (observed as a stalled/slow request body upload on a concurrent request).
    auto* loop = trantor::EventLoop::getEventLoopOfCurrentThread();
    std::thread([request = std::move(request), requested_outputs = std::move(requested_outputs),
                 loop, callback]() mutable {
        HttpResponsePtr response;
        try {
            TensorInferenceResponse result =
                qai_forge::QaiForge::getInstance().infer(std::move(request));

            response = makeJson({
                {"id",         result.request_id},
                {"model_name", result.model},
                {"outputs",    buildRawOutputsJson(result, requested_outputs)},
            });

        } catch (const OipBinaryParseError& e) {
            response = makeParseErrorResponse(std::string("Output shared memory error: ") + e.what());
        } catch (const GenAIException& e) {
            response = common::errors::makeErrorResponse(e);
        } catch (const std::exception& e) {
            response = makeError(500, std::string("Internal error: ") + e.what());
        }

        loop->queueInLoop([callback, response]() { callback(response); });
    }).detach();
}

// ─────────────────────────────────────────────────────────────────────────────────
// POST /v2/models/{model}/infer_postprocess — Predictive AI inference + postprocess
// ─────────────────────────────────────────────────────────────────────────────────
#ifdef QAISERVE_ENABLE_POSTPROCESS
void InferController::inferPostprocess(
    const HttpRequestPtr& req,
    std::function<void(const HttpResponsePtr&)>&& callback,
    const std::string& model_name)
{
    // Model config (validates model exists)
    const ModelConfig* model_cfg = ModelConfigManager::getInstance().getModelConfig(model_name);
    // Component fragment: treat as not-found, same as infer() above.
    if (!model_cfg || !model_cfg->parent.empty()) {
        callback(makeError(404, "Model '" + model_name + "' not found."));
        return;
    }
    if (model_cfg->model_type != "predictive") {
        callback(makeError(400,
            "Model '" + model_name + "' is a generative model. "
            "Use POST /v2/models/" + model_name + "/generate instead."));
        return;
    }

    // Parse request body -> TensorInferenceRequest (same helper as /infer)
    TensorInferenceRequest infer_req;
    try {
        infer_req = buildInferRequest(req, model_name);
    } catch (const OipBinaryParseError& e) {
        callback(makeParseErrorResponse(std::string("Request parse error: ") + e.what()));
        return;
    }

    // The postprocess is matched against the model's full output layout
    // (matchLayout below) and expects every output tensor, so a client-supplied
    // "outputs" subset must not narrow what inference returns. Empty = all.
    infer_req.output_names.clear();

    // Look up postprocess by name (done before the inference thread so
    // an unknown postprocess fails fast without paying for inference first)
    const std::string postprocess_name = req->getParameter("postprocess");
    const auto* info = PostprocessRegistry::getInstance().find(postprocess_name);
    if (!info) {
        callback(makeError(400, "unknown postprocess: " + postprocess_name));
        return;
    }

    // Tensor Layout match check between model output and postprocess input
    int layout_idx = PostprocessRegistry::matchLayout(info->layouts, model_cfg->output_specs);
    if (layout_idx < 0) {
        callback(makeError(422, "model/postprocess layout mismatch"));
        return;
    }

    // Build PostprocessConfig from query params + model tensor specs
    PostprocessConfig pp_cfg;
    pp_cfg.image_width  = parseIntParam(req, "image_width", 0);
    pp_cfg.image_height = parseIntParam(req, "image_height", 0);
    pp_cfg.include_raw  = req->getParameter("include_raw") == "true";
    pp_cfg.layout_index = layout_idx;  // postprocess branches on this
    pp_cfg.input_specs  = model_cfg->input_specs;
    pp_cfg.output_specs = model_cfg->output_specs;  // carries quant_scale/quant_zero_point
    // Resolved from ModelConfig::config_file's directory (labels.txt is
    // expected alongside the model file) — postprocessors needing class
    // names read this path via PostprocessUtils::loadLabelsFile(); empty
    // if config_file is empty.
    pp_cfg.labels_path = resolveLabelsPath(*model_cfg);
    for (const auto& [k, v] : req->getParameters())
        pp_cfg.extra[k] = v;  // all query params forwarded; postprocess reads what it needs

    // Run inference — same call /infer uses today, and (like /infer) this
    // whole handler body runs on a detached std::thread, not the Drogon IO
    // loop, since inference can block for seconds. process() below
    // therefore executes concurrently across threads for concurrent
    // requests — instance is required to be stateless.
    auto* loop = trantor::EventLoop::getEventLoopOfCurrentThread();
    std::thread([infer_req = std::move(infer_req), pp_cfg, info, loop, callback]() mutable {
        HttpResponsePtr response;
        try {
            TensorInferenceResponse raw =
                qai_forge::QaiForge::getInstance().infer(std::move(infer_req));

            // Decode — stateless instance, no allocation. Wrapped in
            // try/catch like every other handler (/infer, /generate) —
            // there is no Drogon exception filter/global handler in this
            // codebase, so each handler is responsible for its own try/catch.
            nlohmann::json result;
            try {
                result = info->instance->process(raw, pp_cfg);
            } catch (const std::exception& e) {
                response = makeError(500, std::string("postprocess error: ") + e.what());
                loop->queueInLoop([callback, response]() { callback(response); });
                return;
            }

            // Optionally attach raw tensors
            if (pp_cfg.include_raw) {
                result["outputs"] = buildRawOutputsJson(raw);
            }

            response = makeJson(result);

        } catch (const GenAIException& e) {
            response = common::errors::makeErrorResponse(e);
        } catch (const std::exception& e) {
            response = makeError(500, std::string("Internal error: ") + e.what());
        }

        loop->queueInLoop([callback, response]() { callback(response); });
    }).detach();
}
#endif // QAISERVE_ENABLE_POSTPROCESS

// ─────────────────────────────────────────────────────────────────────────────
// POST /v2/models/{model}/generate — Generative AI blocking
// ─────────────────────────────────────────────────────────────────────────────
void InferController::generate(
    const HttpRequestPtr& req,
    std::function<void(const HttpResponsePtr&)>&& callback,
    const std::string& model_name)
{
    const auto http_enter_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    const auto http_thread_id = std::hash<std::thread::id>{}(
        std::this_thread::get_id());
    LOG_INFO << "[ConcurrencyTrace] HTTP_ENTER model=" << model_name
             << " thread=" << http_thread_id
             << " time_ns=" << http_enter_ns;

    auto& cfg = ModelConfigManager::getInstance();
    if (!cfg.validateModel(model_name)) {
        callback(makeError(404, "Model '" + model_name + "' not found."));
        return;
    }
    if (const std::string model_type = cfg.getModelType(model_name); model_type != "generative") {
        if (model_type == "decision") {
            callback(makeError(400,
                "Model '" + model_name + "' is a decision model. "
                "Use POST /v1/systemone instead."));
        } else {
            callback(makeError(400,
                "Model '" + model_name + "' is a predictive model. "
                "Use POST /v2/models/" + model_name + "/infer instead."));
        }
        return;
    }

    // Parse request — JSON or multipart (VLM)
    OipGenerateRequest oip_req;
    try {
        std::string content_type = req->getHeader("Content-Type");
        if (MultipartParser::isMultipart(content_type)) {
            std::string boundary = MultipartParser::extractBoundary(content_type);
            auto parts = MultipartParser::parse(std::string(req->getBody()), boundary);

            // "request" part contains the JSON
            auto it = parts.find("request");
            if (it == parts.end()) {
                callback(makeError(400, "Multipart request missing 'request' part"));
                return;
            }
            std::string json_str(it->second.data.begin(), it->second.data.end());
            oip_req = OipGenerateRequest::fromJson(json::parse(json_str));

            // Collect image parts: image_0, image_1, ...
            for (int i = 0; ; ++i) {
                auto img_it = parts.find("image_" + std::to_string(i));
                if (img_it == parts.end()) break;
                oip_req.images.push_back(img_it->second.data);
            }
        } else {
            oip_req = OipGenerateRequest::fromJson(json::parse(req->getBody()));
        }
        resolveShmImageRefs(oip_req);
    } catch (const std::exception& e) {
        callback(makeError(400, std::string("Request parse error: ") + e.what()));
        return;
    }

    if (!oip_req.text_input.has_value() && !oip_req.messages.has_value()) {
        callback(makeError(400, "Either 'text_input' or 'messages' is required."));
        return;
    }

    // Build inference request
    CreateChatCompletionRequest chat_req = buildChatRequest(oip_req, model_name);

    qai_forge::GenerateOptions opts =
        makeOipGenerateOptions(oip_req, chat_req);

    // Route to QaiForge::generate (generative AI) on a background thread.
    // generate() runs synchronously and blocks for the full duration of
    // inference — running it directly on this Drogon IO thread would pin
    // that thread for the whole call, capping real request concurrency at
    // the number of Drogon IO threads instead of the model's own batch
    // capacity (see /infer above for the same reasoning).
    auto* loop = trantor::EventLoop::getEventLoopOfCurrentThread();
    std::thread([chat_req = std::move(chat_req), opts = std::move(opts),
                 model_name, loop, callback]() mutable {
        const auto before_qai_forge_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        const auto before_qai_forge_thread_id = std::hash<std::thread::id>{}(
            std::this_thread::get_id());
        LOG_INFO << "[ConcurrencyTrace] BEFORE_QAIFORGE_GENERATE model=" << model_name
                 << " session=" << opts.session_id
                 << " thread=" << before_qai_forge_thread_id
                 << " time_ns=" << before_qai_forge_ns;

        HttpResponsePtr response;
        try {
            StandardResponse resp =
                qai_forge::QaiForge::getInstance().generate(chat_req, opts);

            OipGenerateResponse oip_resp;
            oip_resp.model_name        = model_name;
            oip_resp.text_output       = resp.content.value_or("");
            oip_resp.reasoning_output  = resp.reasoning_content.value_or("");
            oip_resp.finish_reason     = resp.finish_reason;
            oip_resp.prompt_tokens     = resp.prompt_tokens;
            oip_resp.completion_tokens = resp.completion_tokens;

            response = makeJson(oip_resp.toJson());

        } catch (const GenAIException& e) {
            response = common::errors::makeErrorResponse(e);
        } catch (const std::exception& e) {
            response = makeError(500, std::string("Internal error: ") + e.what());
        }

        loop->queueInLoop([callback, response]() { callback(response); });
    }).detach();
}

// ─────────────────────────────────────────────────────────────────────────────
// POST /v2/models/{model}/generate_stream — Generative AI SSE streaming
// ─────────────────────────────────────────────────────────────────────────────
void InferController::generateStream(
    const HttpRequestPtr& req,
    std::function<void(const HttpResponsePtr&)>&& callback,
    const std::string& model_name)
{
    auto& cfg = ModelConfigManager::getInstance();
    if (!cfg.validateModel(model_name)) {
        callback(makeError(404, "Model '" + model_name + "' not found."));
        return;
    }
    if (const std::string model_type = cfg.getModelType(model_name); model_type != "generative") {
        if (model_type == "decision") {
            callback(makeError(400,
                "Model '" + model_name + "' is a decision model. "
                "Use POST /v1/systemone instead."));
        } else {
            callback(makeError(400,
                "Model '" + model_name + "' is a predictive model. "
                "Use POST /v2/models/" + model_name + "/infer instead."));
        }
        return;
    }

    // Parse request
    OipGenerateRequest oip_req;
    try {
        std::string content_type = req->getHeader("Content-Type");
        if (MultipartParser::isMultipart(content_type)) {
            std::string boundary = MultipartParser::extractBoundary(content_type);
            auto parts = MultipartParser::parse(std::string(req->getBody()), boundary);
            auto it = parts.find("request");
            if (it == parts.end()) {
                callback(makeError(400, "Multipart request missing 'request' part"));
                return;
            }
            std::string json_str(it->second.data.begin(), it->second.data.end());
            oip_req = OipGenerateRequest::fromJson(json::parse(json_str));
            for (int i = 0; ; ++i) {
                auto img_it = parts.find("image_" + std::to_string(i));
                if (img_it == parts.end()) break;
                oip_req.images.push_back(img_it->second.data);
            }
        } else {
            oip_req = OipGenerateRequest::fromJson(json::parse(req->getBody()));
        }
        resolveShmImageRefs(oip_req);
    } catch (const std::exception& e) {
        callback(makeError(400, std::string("Request parse error: ") + e.what()));
        return;
    }

    if (!oip_req.text_input.has_value() && !oip_req.messages.has_value()) {
        callback(makeError(400, "Either 'text_input' or 'messages' is required."));
        return;
    }

    CreateChatCompletionRequest chat_req = buildChatRequest(oip_req, model_name);
    chat_req.stream = true;

    // Set up SSE response.
    // newAsyncStreamResponse lambda must NOT return until all SSE data is sent.
    // QaiForge::generateStream is async (returns immediately, pushes tokens via
    // callbacks from the scheduler thread). We use a promise/future to block the
    // lambda until onComplete/onError/onCancelled fires, keeping the stream open.
    auto sse_resp = HttpResponse::newAsyncStreamResponse(
        [model_name, chat_req, oip_req]
        (drogon::ResponseStreamPtr stream) mutable {
            int completion_tokens = 0;
            auto shared_stream = std::shared_ptr<drogon::ResponseStream>(std::move(stream));
            auto done_promise = std::make_shared<std::promise<void>>();
            auto done_future  = done_promise->get_future();

            try {
                qai_forge::GenerateOptions opts =
                    makeOipGenerateOptions(oip_req, chat_req);

                qai_forge::StreamCallbacks callbacks;
                callbacks.onToken = [shared_stream, model_name, &completion_tokens]
                    (const StreamChunk& chunk) mutable {
                        OipStreamChunk oip_chunk;
                        oip_chunk.model_name = model_name;

                        if (chunk.finish_reason.has_value() && !chunk.finish_reason->empty()) {
                            oip_chunk.finish_reason     = chunk.finish_reason.value();
                            oip_chunk.completion_tokens = completion_tokens;
                        } else {
                            if (chunk.content_delta.has_value()) {
                                oip_chunk.text_output = chunk.content_delta.value();
                                completion_tokens++;
                            }
                            if (chunk.reasoning_content.has_value()) {
                                oip_chunk.reasoning_output = chunk.reasoning_content.value();
                            }
                        }

                        std::string event;
                        try {
                            event = "data: " + oip_chunk.toJson().dump() + "\n\n";
                        } catch (const std::exception& e) {
                            LOG_WARN << "[InferController] toJson/dump failed: "
                                     << e.what();
                            return;
                        }
                        try {
                            shared_stream->send(event);
                        } catch (const std::exception& e) {
                            LOG_WARN << "[InferController] shared_stream->send failed: "
                                     << e.what();
                        } catch (...) {
                            LOG_WARN << "[InferController] shared_stream->send failed (unknown)";
                        }
                    };
                callbacks.onComplete = [shared_stream, done_promise](const StandardResponse& resp) {
                    shared_stream->send("data: [DONE]\n\n");
                    shared_stream->close();
                    done_promise->set_value();
                };
                callbacks.onError = [shared_stream, done_promise](const GenAIException& e) {
                    std::string err_event = "data: {\"error\":\"" + std::string(e.what()) + "\"}\n\n";
                    shared_stream->send(err_event);
                    shared_stream->close();
                    done_promise->set_value();
                };
                callbacks.onCancelled = [shared_stream, done_promise]() {
                    std::string cancel_event = "data: {\"error\":\"Request cancelled\"}\n\n";
                    shared_stream->send(cancel_event);
                    shared_stream->close();
                    done_promise->set_value();
                };

                qai_forge::QaiForge::getInstance().generateStream(
                    chat_req,
                    callbacks,
                    opts);

            } catch (const std::exception& e) {
                std::string err_event = "data: {\"error\":\"" + std::string(e.what()) + "\"}\n\n";
                shared_stream->send(err_event);
                shared_stream->close();
                done_promise->set_value();
            }

            // Block until the scheduler finishes (calls onComplete/onError/onCancelled)
            done_future.wait();
        });

    sse_resp->setStatusCode(k200OK);
    sse_resp->setContentTypeString("text/event-stream");
    sse_resp->addHeader("Cache-Control", "no-cache");
    sse_resp->addHeader("X-Accel-Buffering", "no");
    callback(sse_resp);
}

// ─────────────────────────────────────────────────────────────────────────────
// GET /v2/health/ready
// ─────────────────────────────────────────────────────────────────────────────
void InferController::healthReady(
    const HttpRequestPtr& /*req*/,
    std::function<void(const HttpResponsePtr&)>&& callback)
{
    auto models = ModelConfigManager::getInstance().getAvailableModels();
    if (models.empty()) {
        callback(makeJson({{"ready", false}, {"message", "No models loaded"}},
                          k503ServiceUnavailable));
        return;
    }
    callback(makeJson({{"ready", true}}));
}

// ─────────────────────────────────────────────────────────────────────────────
// GET /v2/health/live
// ─────────────────────────────────────────────────────────────────────────────
void InferController::healthLive(
    const HttpRequestPtr& /*req*/,
    std::function<void(const HttpResponsePtr&)>&& callback)
{
    callback(makeJson({{"live", true}}));
}
