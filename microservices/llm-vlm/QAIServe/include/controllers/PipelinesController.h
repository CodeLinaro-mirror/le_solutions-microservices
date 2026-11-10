// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#ifdef QAISERVE_ENABLE_PIPELINES

// ─────────────────────────────────────────────────────────────────────────────
// PipelinesController — optional pipeline/ensemble HTTP endpoints.
//
// Routes:
//   POST /v2/pipelines/{name}      — register a named pipeline
//   POST /v2/pipelines/{name}/run  — run a registered pipeline
//   POST /v2/pipelines/run         — compile + run an inline pipeline spec
//   GET  /v2/pipelines             — list registered pipeline names
//   GET  /v2/pipelines/{name}      — get a registered pipeline's full spec
//
// Only does HTTP JSON parsing -> QaiServePipelineManager call -> response
// serialization. Graph validation, sorting, dispatch, and execution all
// live in qai_forge::pipelines, never duplicated here.
// ─────────────────────────────────────────────────────────────────────────────

#include <drogon/HttpController.h>
#include <string>

using namespace drogon;

class PipelinesController : public drogon::HttpController<PipelinesController> {
public:
    METHOD_LIST_BEGIN
        ADD_METHOD_TO(PipelinesController::listPipelines,
                      "/v2/pipelines", Get, Options);

        ADD_METHOD_TO(PipelinesController::getPipeline,
                      "/v2/pipelines/{1}", Get, Options);

        ADD_METHOD_TO(PipelinesController::registerPipeline,
                      "/v2/pipelines/{1}", Post, Options);

        ADD_METHOD_TO(PipelinesController::runRegisteredPipeline,
                      "/v2/pipelines/{1}/run", Post, Options);

        ADD_METHOD_TO(PipelinesController::runInlinePipeline,
                      "/v2/pipelines/run", Post, Options);
    METHOD_LIST_END

    /**
     * GET /v2/pipelines
     *
     * Returns the list of currently-registered pipeline names.
     */
    void listPipelines(const HttpRequestPtr& req,
                        std::function<void(const HttpResponsePtr&)>&& callback);

    /**
     * GET /v2/pipelines/{name}
     *
     * Returns the registered pipeline's full PipelineSpec as JSON.
     *
     * 200: spec JSON (name, inputs, outputs, stages). 404: unknown pipeline.
     */
    void getPipeline(const HttpRequestPtr& req,
                      std::function<void(const HttpResponsePtr&)>&& callback,
                      const std::string& name);

    /**
     * POST /v2/pipelines/{name}
     *
     * Body: a PipelineSpec JSON document. Compiles and registers it under
     * `name` (path param overrides the body's own "name" field).
     *
     * 201: {"registered": "<name>"}. 400: malformed JSON/spec error.
     * 409: name already registered.
     */
    void registerPipeline(const HttpRequestPtr& req,
                           std::function<void(const HttpResponsePtr&)>&& callback,
                           const std::string& name);

    /**
     * POST /v2/pipelines/{name}/run
     *
     * Body: a PipelineInputs JSON document keyed by input edge name.
     *
     * 200: output edges as flat JSON (plus "_trace" if ?trace=true).
     * 404: unknown pipeline. 400: bad input/spec error. 500: inference error.
     */
    void runRegisteredPipeline(const HttpRequestPtr& req,
                                std::function<void(const HttpResponsePtr&)>&& callback,
                                const std::string& name);

    /**
     * POST /v2/pipelines/run
     *
     * Body: {"spec": <PipelineSpec JSON>, "inputs": <PipelineInputs JSON>}.
     * Compiles and runs immediately without persisting to the registry.
     * Same response shape as runRegisteredPipeline(), minus the 404 case.
     */
    void runInlinePipeline(const HttpRequestPtr& req,
                            std::function<void(const HttpResponsePtr&)>&& callback);
};

#endif // QAISERVE_ENABLE_PIPELINES
