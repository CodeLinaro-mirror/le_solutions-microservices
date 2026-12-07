// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#ifdef QAISERVE_ENABLE_PIPELINES

#include "controllers/PipelinesController.h"
#include "errors/HttpErrorFormatter.h"
#include "pipelines/QaiServePipelineManager.h"
#include "qai_forge/extensions/pipelines/PipelineSpecJson.h"
#include "qai_forge/extensions/pipelines/PipelineExecutor.h"
#include "qai_forge/extensions/pipelines/PostprocessTransformResolver.h"
#include "qai_forge/QaiForge.h"
#include "qai_forge/InternalDTOs.h"

#include <drogon/HttpResponse.h>
#include <nlohmann/json.hpp>
#include <trantor/net/EventLoop.h>

#include <thread>

using json = nlohmann::ordered_json;
using qai_forge::pipelines::PipelineInputs;
using qai_forge::pipelines::PipelineResponse;
using qai_forge::pipelines::PipelineRunOptions;
using qai_forge::pipelines::PipelineSpec;
using qai_forge::pipelines::PipelineSpecError;
using qai_forge::pipelines::PipelineSpecJson;

namespace {

HttpResponsePtr makeError(int status, const std::string& message) {
    json body = {{"error", {{"message", message}, {"code", status}}}};
    auto resp = HttpResponse::newHttpResponse();
    resp->setStatusCode(static_cast<HttpStatusCode>(status));
    resp->setContentTypeCode(CT_APPLICATION_JSON);
    resp->setBody(body.dump());
    return resp;
}

HttpResponsePtr makeJson(const json& body, HttpStatusCode code = k200OK) {
    auto resp = HttpResponse::newHttpResponse();
    resp->setStatusCode(code);
    resp->setContentTypeCode(CT_APPLICATION_JSON);
    resp->setBody(body.dump());
    return resp;
}

json pipelineResponseToJson(const PipelineResponse& response) {
    nlohmann::json converted = PipelineSpecJson::toJson(response);
    // nlohmann::ordered_json and nlohmann::json share a wire format —
    // round-trip through dump()/parse() to convert between the two
    // specializations without duplicating PipelineSpecJson's logic.
    return json::parse(converted.dump());
}

PipelineInputs parseInputsBody(const std::string& body) {
    nlohmann::json doc;
    try {
        doc = nlohmann::json::parse(body);
    } catch (const std::exception& e) {
        throw PipelineSpecError(std::string("invalid JSON body: ") + e.what());
    }
    return PipelineSpecJson::parseInputs(doc);
}

PipelineRunOptions parseRunOptions(const HttpRequestPtr& req) {
    PipelineRunOptions options;
    options.trace = req->getParameter("trace") == "true";
    return options;
}

} // namespace

// ─────────────────────────────────────────────────────────────────────────────
// GET /v2/pipelines
// ─────────────────────────────────────────────────────────────────────────────
void PipelinesController::listPipelines(
    const HttpRequestPtr& /*req*/,
    std::function<void(const HttpResponsePtr&)>&& callback)
{
    json arr = json::array();
    for (const auto& name : QaiServePipelineManager::getInstance().list()) {
        arr.push_back(name);
    }
    callback(makeJson(arr));
}

// ─────────────────────────────────────────────────────────────────────────────
// GET /v2/pipelines/{name}
// ─────────────────────────────────────────────────────────────────────────────
void PipelinesController::getPipeline(
    const HttpRequestPtr& /*req*/,
    std::function<void(const HttpResponsePtr&)>&& callback,
    const std::string& name)
{
    auto& registry = QaiServePipelineManager::getInstance();
    if (!registry.has(name)) {
        callback(makeError(404, "pipeline '" + name + "' not found"));
        return;
    }
    nlohmann::json converted = PipelineSpecJson::toJson(registry.get(name));
    callback(makeJson(json::parse(converted.dump())));
}

// ─────────────────────────────────────────────────────────────────────────────
// POST /v2/pipelines/{name}
// ─────────────────────────────────────────────────────────────────────────────
void PipelinesController::registerPipeline(
    const HttpRequestPtr& req,
    std::function<void(const HttpResponsePtr&)>&& callback,
    const std::string& name)
{
    if (QaiServePipelineManager::getInstance().has(name)) {
        callback(makeError(409, "pipeline '" + name + "' is already registered"));
        return;
    }

    PipelineSpec spec;
    try {
        nlohmann::json doc = nlohmann::json::parse(req->getBody());
        // The path parameter is authoritative — overwrite the body's own
        // "name" field (if present) so the two can never disagree, and so
        // a client need not even include "name" in the body.
        doc["name"] = name;
        spec = PipelineSpecJson::parse(doc);
    } catch (const PipelineSpecError& e) {
        callback(makeError(400, std::string("pipeline spec error: ") + e.what()));
        return;
    } catch (const std::exception& e) {
        callback(makeError(400, std::string("request parse error: ") + e.what()));
        return;
    }

    try {
        QaiServePipelineManager::getInstance().registerPipeline(std::move(spec));
    } catch (const PipelineSpecError& e) {
        callback(makeError(400, std::string("pipeline compilation error: ") + e.what()));
        return;
    }

    callback(makeJson({{"registered", name}}, k201Created));
}

// ─────────────────────────────────────────────────────────────────────────────
// POST /v2/pipelines/{name}/run
// ─────────────────────────────────────────────────────────────────────────────
void PipelinesController::runRegisteredPipeline(
    const HttpRequestPtr& req,
    std::function<void(const HttpResponsePtr&)>&& callback,
    const std::string& name)
{
    if (!QaiServePipelineManager::getInstance().has(name)) {
        callback(makeError(404, "pipeline '" + name + "' not found"));
        return;
    }

    PipelineInputs inputs;
    try {
        inputs = parseInputsBody(std::string(req->getBody()));
    } catch (const PipelineSpecError& e) {
        callback(makeError(400, std::string("pipeline inputs error: ") + e.what()));
        return;
    }

    const PipelineRunOptions options = parseRunOptions(req);

    // Run the pipeline on a background thread: execution blocks for the
    // full multi-stage graph, which would otherwise pin a Drogon IO thread.
    auto* loop = trantor::EventLoop::getEventLoopOfCurrentThread();
    std::thread([name, inputs = std::move(inputs), options, loop,
                 callback]() mutable {
        HttpResponsePtr response;
        try {
            PipelineResponse result =
                QaiServePipelineManager::getInstance().run(name, inputs, options);
            response = makeJson(pipelineResponseToJson(result));
        } catch (const PipelineSpecError& e) {
            response = makeError(400, std::string("pipeline execution error: ") + e.what());
        } catch (const GenAIException& e) {
            response = common::errors::makeErrorResponse(e);
        } catch (const std::exception& e) {
            response = makeError(500, std::string("internal error: ") + e.what());
        }
        loop->queueInLoop([callback, response]() { callback(response); });
    }).detach();
}

// ─────────────────────────────────────────────────────────────────────────────
// POST /v2/pipelines/run
// ─────────────────────────────────────────────────────────────────────────────
void PipelinesController::runInlinePipeline(
    const HttpRequestPtr& req,
    std::function<void(const HttpResponsePtr&)>&& callback)
{
    PipelineSpec spec;
    PipelineInputs inputs;
    try {
        nlohmann::json doc = nlohmann::json::parse(req->getBody());
        if (!doc.contains("spec")) {
            callback(makeError(400, "request body must contain a 'spec' field"));
            return;
        }
        spec = PipelineSpecJson::parse(doc.at("spec"));
        if (doc.contains("inputs")) {
            inputs = PipelineSpecJson::parseInputs(doc.at("inputs"));
        }
    } catch (const PipelineSpecError& e) {
        callback(makeError(400, std::string("pipeline spec error: ") + e.what()));
        return;
    } catch (const std::exception& e) {
        callback(makeError(400, std::string("request parse error: ") + e.what()));
        return;
    }

    const PipelineRunOptions options = parseRunOptions(req);

    // Run the pipeline on a background thread: execution blocks for the
    // full multi-stage graph, which would otherwise pin a Drogon IO thread.
    auto* loop = trantor::EventLoop::getEventLoopOfCurrentThread();
    std::thread([spec = std::move(spec), inputs = std::move(inputs), options,
                 loop, callback]() mutable {
        HttpResponsePtr response;
        try {
            qai_forge::pipelines::PipelineExecutor executor(
                qai_forge::pipelines::PipelineServices{
                    qai_forge::QaiForge::getInstance(),
                    // No public accessor for a registry's services, so an inline
                    // run uses its own resolver — cheap, no real state.
                    []() -> qai_forge::pipelines::TransformResolver& {
                        static qai_forge::pipelines::PostprocessTransformResolver resolver;
                        return resolver;
                    }(),
                });
            PipelineResponse result = executor.run(spec, inputs, options);
            response = makeJson(pipelineResponseToJson(result));
        } catch (const PipelineSpecError& e) {
            response = makeError(400, std::string("pipeline execution error: ") + e.what());
        } catch (const GenAIException& e) {
            response = common::errors::makeErrorResponse(e);
        } catch (const std::exception& e) {
            response = makeError(500, std::string("internal error: ") + e.what());
        }
        loop->queueInLoop([callback, response]() { callback(response); });
    }).detach();
}

#endif // QAISERVE_ENABLE_PIPELINES
