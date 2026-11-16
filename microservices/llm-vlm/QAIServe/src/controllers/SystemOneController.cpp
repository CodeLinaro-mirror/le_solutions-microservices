// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

// ─────────────────────────────────────────────────────────────────────────────
// SystemOneController — Implementation
// ─────────────────────────────────────────────────────────────────────────────

#include "controllers/SystemOneController.h"
#include "qai_forge/QaiForge.h"
#include "qai_forge/DecisionDTOs.h"
#include "qai_forge/InternalDTOs.h"
#include "errors/HttpErrorFormatter.h"

#include <drogon/HttpResponse.h>
#include <trantor/net/EventLoop.h>
#include <nlohmann/json.hpp>

#include <stdexcept>
#include <thread>
#include <utility>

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

// Keep parse errors in the envelope used by inference routes.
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

// Reads only the declared MIME type; the worker validates the complete data URL.
std::string sniffDataUrlMime(const std::string& url) {
    if (url.rfind("data:", 0) != 0) return "";
    auto comma = url.find(',');
    if (comma == std::string::npos) return "";
    std::string header = url.substr(5, comma - 5); // between "data:" and ','
    auto semi = header.find(';');
    return semi == std::string::npos ? header : header.substr(0, semi);
}

qai_forge::DecisionQuestionType parseQuestionType(const std::string& type_str) {
    if (type_str == "choice") return qai_forge::DecisionQuestionType::Choice;
    if (type_str == "score")  return qai_forge::DecisionQuestionType::Score;
    if (type_str == "noul")   return qai_forge::DecisionQuestionType::Noul;
    throw std::invalid_argument(
        "questions[].type must be 'choice', 'score' or 'noul', got '" + type_str + "'");
}

const char* questionTypeToString(qai_forge::DecisionQuestionType type) {
    switch (type) {
        case qai_forge::DecisionQuestionType::Choice: return "choice";
        case qai_forge::DecisionQuestionType::Score:  return "score";
        case qai_forge::DecisionQuestionType::Noul:   return "noul";
    }
    return "choice";
}

// QaiForge normalizes both HTTP and direct C++ requests.
qai_forge::DecisionQuestion parseQuestion(const std::string& name, const json& q) {
    if (!q.is_object()) {
        throw std::invalid_argument("questions['" + name + "'] must be an object");
    }

    qai_forge::DecisionQuestion question;
    question.name = name;

    if (!q.contains("type") || !q["type"].is_string()) {
        throw std::invalid_argument(
            "questions['" + name + "'].type is required and must be a string");
    }
    question.type = parseQuestionType(q["type"].get<std::string>());

    if (!q.contains("instructions")) {
        throw std::invalid_argument(
            "questions['" + name + "'].instructions is required");
    }
    // Preserve the object form used for spoken-audio instructions.
    question.instructions = q["instructions"];

    if (q.contains("criteria") && !q["criteria"].is_null()) {
        // Preserve canonical criteria; normalization handles options-only C++ requests.
        question.option_descriptions = q["criteria"];
    }

    return question;
}

qai_forge::DecisionRequest parseDecisionRequest(const json& body) {
    if (!body.is_object()) {
        throw std::invalid_argument("Request body must be a JSON object");
    }

    qai_forge::DecisionRequest request;

    if (!body.contains("model") || !body["model"].is_string() ||
        body["model"].get<std::string>().empty()) {
        throw std::invalid_argument("'model' is required and must be a non-empty string");
    }
    request.model = body["model"].get<std::string>();

    // State requirements vary by decision type; leave validation to the worker.
    request.state = body.contains("state") ? body["state"] : json(nullptr);

    if (body.contains("videos") && !body["videos"].is_null()) {
        throw std::invalid_argument("'videos' is not supported for decision models");
    }

    // Treat images/files as aliases; reject video before worker decoding.
    // The worker checks model-specific image/audio support.
    for (const char* key : {"images", "files"}) {
        if (!body.contains(key) || body[key].is_null()) continue;
        if (!body[key].is_array()) {
            throw std::invalid_argument(std::string("'") + key + "' must be an array");
        }
        for (const auto& item : body[key]) {
            if (!item.is_string()) {
                throw std::invalid_argument(
                    std::string("'") + key + "' entries must be strings (data URLs)");
            }
            const std::string url = item.get<std::string>();
            const std::string mime = sniffDataUrlMime(url);
            if (mime.rfind("video/", 0) == 0) {
                throw std::invalid_argument(
                    std::string("'") + key + "' contains a video (" + mime +
                    ") — video is not supported for decision models");
            }
            if (!mime.empty() && mime.rfind("image/", 0) != 0 && mime.rfind("audio/", 0) != 0) {
                throw std::invalid_argument(
                    std::string("'") + key + "' contains unsupported media type '" + mime +
                    "' — only image/* and audio/* are supported");
            }
            request.media_urls.push_back(std::move(url));
        }
    }

    if (!body.contains("questions") || !body["questions"].is_object() ||
        body["questions"].empty()) {
        throw std::invalid_argument("'questions' is required and must be a non-empty object");
    }
    for (const auto& [name, q] : body["questions"].items()) {
        request.questions.push_back(parseQuestion(name, q));
    }

    if (body.contains("user") && body["user"].is_string()) {
        request.user = body["user"].get<std::string>();
    }

    return request;
}

// Builds a "probabilities"/"legend"-shaped ordered JSON object from a
// vector<pair<string, T>>, preserving the worker's answer order.
template <typename T>
json buildOrderedObject(const std::vector<std::pair<std::string, T>>& entries) {
    json obj = json::object();
    for (const auto& [key, value] : entries) {
        obj[key] = value;
    }
    return obj;
}

// Preserve upstream field presence and ordering in each answer.
json buildAnswerJson(const qai_forge::DecisionAnswer& answer) {
    json a = json::object();
    a["type"] = questionTypeToString(answer.type);

    switch (answer.type) {
        case qai_forge::DecisionQuestionType::Noul:
            a["noul"] = answer.noul.has_value() ? json(answer.noul.value()) : json(nullptr);
            break;
        case qai_forge::DecisionQuestionType::Choice:
            a["choice"] = answer.choice.has_value() ? json(answer.choice.value()) : json(nullptr);
            a["probabilities"] = buildOrderedObject(answer.probabilities);
            a["confidence"] = answer.confidence.has_value()
                ? json(answer.confidence.value()) : json(nullptr);
            break;
        case qai_forge::DecisionQuestionType::Score:
            a["score"] = answer.score.has_value() ? json(answer.score.value()) : json(nullptr);
            a["legend"] = buildOrderedObject(answer.legend);
            a["probabilities"] = buildOrderedObject(answer.probabilities);
            a["confidence"] = answer.confidence.has_value()
                ? json(answer.confidence.value()) : json(nullptr);
            break;
    }
    return a;
}

json buildDecisionResponseJson(const qai_forge::DecisionResponse& response) {
    json answers = json::object();
    for (const auto& [name, answer] : response.answers) {
        answers[name] = buildAnswerJson(answer);
    }
    return json{
        {"model",   response.model},
        {"answers", answers},
        {"usage", {
            {"input_tokens",  response.input_tokens},
            {"output_tokens", response.output_tokens},
        }},
    };
}

} // namespace

// ─────────────────────────────────────────────────────────────────────────────
// POST /v1/systemone — decision model scoring
// ─────────────────────────────────────────────────────────────────────────────
void SystemOneController::createDecision(
    const HttpRequestPtr& req,
    std::function<void(const HttpResponsePtr&)>&& callback)
{
    if (req->method() == Options) {
        auto resp = HttpResponse::newHttpResponse();
        resp->setStatusCode(k204NoContent);
        resp->addHeader("Access-Control-Allow-Origin", "*");
        resp->addHeader("Access-Control-Allow-Methods", "POST, OPTIONS");
        resp->addHeader("Access-Control-Allow-Headers", "Content-Type, Authorization");
        callback(resp);
        return;
    }

    json body;
    try {
        body = json::parse(req->getBody());
    } catch (const std::exception& e) {
        callback(makeParseErrorResponse(std::string("Invalid JSON: ") + e.what()));
        return;
    }

    qai_forge::DecisionRequest request;
    try {
        request = parseDecisionRequest(body);
    } catch (const std::exception& e) {
        callback(makeParseErrorResponse(e.what()));
        return;
    }

    // decide() blocks, so run it off the Drogon event loop.
    auto* loop = trantor::EventLoop::getEventLoopOfCurrentThread();
    const std::string requested_model = request.model;
    std::thread([request = std::move(request), requested_model, loop, callback]() mutable {
        HttpResponsePtr response;
        try {
            qai_forge::DecisionResponse result =
                qai_forge::QaiForge::getInstance().decide(std::move(request));
            response = makeJson(buildDecisionResponseJson(result));
        } catch (const GenAIException& e) {
            if (e.code == GenAIErrorCode::MODEL_NOT_FOUND) {
                response = makeError(
                    404, "Model '" + requested_model + "' not found.");
            } else {
                response = common::errors::makeErrorResponse(e);
            }
        } catch (const std::exception& e) {
            response = makeError(500, std::string("Internal error: ") + e.what());
        }

        loop->queueInLoop([callback, response]() { callback(response); });
    }).detach();
}
