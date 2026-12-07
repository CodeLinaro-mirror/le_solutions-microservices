// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

// ─────────────────────────────────────────────────────────────────────────────
// ResponsesController — Layer 1 (Drogon HTTP Adapter for Responses API)
//
// Implements the OpenAI Responses API (limited on-device subset).
// Calls ChatOrchestrator (qai-forge SDK) and formats results into the
// Responses API wire format.
//
// MCP support (Layer 1.5):
//   When tools[] contains {type:"mcp"} entries, the request is routed through
//   McpAgenticLoop which drives the autonomous tool-call cycle. The loop
//   translates MCP tool schemas to function format before passing to Layer 2.
//
// Input conversion:
//   Responses API `input` (string or array) → ChatCompletionRequest `messages[]`
//   `previous_response_id` → response lineage lookup via ResponseStore
//
// Output conversion:
//   StandardResponse / StreamChunk → Responses API `output[]` array
//   McpCallRecord[]               → `mcp_call` output items
// ─────────────────────────────────────────────────────────────────────────────

#include "controllers/ResponsesController.h"
#include "ResponseStore.h"
#include "ResponsesConstants.h"
#include "ResponsesUtils.h"
#include "TokenBudgetUtils.h"
#include "mcp/McpAgenticLoop.h"
#include "mcp/McpClientRegistry.h"
#include "mcp/NativeToolRegistry.h"
#include "errors/HttpErrorFormatter.h"
#include "qai_forge/InternalDTOs.h"
#include "qai_forge/errors/ErrorCodeMapping.h"
#include "qai_forge/managers/ModelConfigManager.h"
#include "qai_forge/utils/Logger.h"
#include "qai_forge/QaiForge.h"
#include <nlohmann/json.hpp>
#include <trantor/net/EventLoop.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

using json = nlohmann::ordered_json;

namespace {

// nlohmann::json's .value(key, default) only falls back to `default` when
// the key is absent — if the key is present but explicitly null,
// .value<std::string>() throws json::type_error.302. This helper treats an
// explicit null the same as an absent key.
std::string getStringOrDefault(const json& obj,
                                const std::string& key,
                                const std::string& def = "") {
    if (!obj.is_object() || !obj.contains(key) || obj[key].is_null()) {
        return def;
    }
    const json& val = obj[key];
    return val.is_string() ? val.get<std::string>() : def;
}

} // namespace

// ─────────────────────────────────────────────────────────────────────────────
// Helpers
// ─────────────────────────────────────────────────────────────────────────────
enum class RetrieveStreamParam {
    Disabled,
    Enabled,
    Invalid
};

static RetrieveStreamParam parse_retrieve_stream_param(const std::string& raw) {
    if (raw.empty() || raw == "false" || raw == "False" || raw == "FALSE"
        || raw == "0") {
        return RetrieveStreamParam::Disabled;
    }
    if (raw == "true" || raw == "True" || raw == "TRUE" || raw == "1") {
        return RetrieveStreamParam::Enabled;
    }
    return RetrieveStreamParam::Invalid;
}

static bool parse_input_items_limit(const std::string& raw, int& limit) {
    if (raw.empty()) {
        limit = 20;
        return true;
    }
    if (!std::all_of(raw.begin(), raw.end(), [](unsigned char c) {
            return std::isdigit(c);
        })) {
        return false;
    }

    char* end = nullptr;
    long parsed = std::strtol(raw.c_str(), &end, 10);
    if (end != raw.c_str() + raw.size() || parsed < 1 || parsed > 100) {
        return false;
    }
    limit = static_cast<int>(parsed);
    return true;
}

static bool parse_input_items_order(const std::string& raw,
                                    std::string& order) {
    if (raw.empty()) {
        order = "desc";
        return true;
    }

    order = raw;
    std::transform(order.begin(), order.end(), order.begin(),
                   [](unsigned char c) {
                       return static_cast<char>(std::tolower(c));
                   });
    return order == "asc" || order == "desc";
}

static bool is_supported_reasoning_effort(const std::string& effort) {
    static const std::unordered_set<std::string> supported = {
        "none", "minimal", "low", "medium", "high", "xhigh", "max"
    };
    return supported.count(effort) > 0;
}

static bool parse_reasoning_effort(
    const json& body,
    std::optional<std::string>& reasoning_effort) {
    reasoning_effort.reset();
    if (!body.contains("reasoning") || body["reasoning"].is_null()) {
        return true;
    }

    const json& reasoning = body["reasoning"];
    if (!reasoning.is_object()) {
        return false;
    }

    for (auto it = reasoning.begin(); it != reasoning.end(); ++it) {
        if (it.value().is_null()) {
            continue;
        }
        if (it.key() == "summary" || it.key() == "max_reasoning_tokens") {
            continue;
        }
        if (it.key() != "effort" || !it.value().is_string()) {
            return false;
        }

        std::string effort = it.value().get<std::string>();
        if (!is_supported_reasoning_effort(effort)) {
            return false;
        }
        reasoning_effort = std::move(effort);
    }

    return true;
}

// Reads the optional "summary" / "max_reasoning_tokens" keys from
// body["reasoning"]. Unlike "effort" (validated above), these are passed
// through to the SDK request body as-is for forward compatibility; qai_forge
// does not yet read them, so no value here can trigger a request failure.
static void parse_reasoning_summary_and_max_tokens(
    const json& body,
    std::string& reasoning_summary,
    std::optional<int>& reasoning_max_tokens) {
    reasoning_summary.clear();
    reasoning_max_tokens.reset();
    if (!body.contains("reasoning") || !body["reasoning"].is_object()) {
        return;
    }
    const json& reasoning = body["reasoning"];
    reasoning_summary = reasoning.value("summary", "");
    if (reasoning.contains("max_reasoning_tokens")
        && !reasoning["max_reasoning_tokens"].is_null()) {
        reasoning_max_tokens = reasoning["max_reasoning_tokens"].get<int>();
    }
}

static json make_assistant_messages(const StandardResponse& result) {
    std::string content = result.content.has_value()
        ? ResponsesUtils::strip_tool_call_protocol_text(result.content.value())
        : "";
    json message = {
        {"role", "assistant"},
        {"content", content}
    };
    if (result.reasoning_content.has_value()
        && !result.reasoning_content.value().empty()) {
        message["_thinking_content"] = result.reasoning_content.value();
    }
    if (result.tool_calls.has_value()
        && !result.tool_calls.value().empty()) {
        message["tool_calls"] = result.tool_calls.value();
    }
    return json::array({message});
}

static json make_store_error_object(const std::string& code,
                                    const std::string& message,
                                    const std::string& param = "") {
    json error = {
        {"code", code},
        {"message", message}
    };
    if (!param.empty()) {
        error["param"] = param;
    }
    return error;
}

static void add_reasoning_usage_details(json& response_obj,
                                        const StandardResponse& result) {
    if (result.reasoning_tokens <= 0) {
        return;
    }
    response_obj["usage"]["output_tokens_details"] = {
        {"reasoning_tokens", result.reasoning_tokens}
    };
}

static bool current_turn_has_tool_response(const json& messages) {
    if (!messages.is_array()) {
        return false;
    }
    for (const auto& message : messages) {
        if (message.is_object() && getStringOrDefault(message, "role", "") == "tool") {
            return true;
        }
    }
    return false;
}

static json combine_runtime_messages(const json& ancestor_messages,
                                     const json& current_messages) {
    json messages = json::array();
    for (const auto& message : ancestor_messages) {
        messages.push_back(message);
    }
    for (const auto& message : current_messages) {
        messages.push_back(message);
    }
    return messages;
}

static qai_forge::ConversationReference make_response_conversation_reference(
    const BeginResponseResult& begin,
    const std::string& previous_response_id) {
    qai_forge::ConversationReference reference;
    reference.namespace_id = "responses.http";
    reference.conversation_id = begin.session_id;
    reference.turn_id = begin.response_id;
    if (!previous_response_id.empty()) {
        reference.parent_policy =
            qai_forge::ConversationParentPolicy::Explicit;
        reference.parent_turn_id = previous_response_id;
    } else {
        reference.parent_policy =
            qai_forge::ConversationParentPolicy::Root;
    }
    return reference;
}

static void collect_tool_call_ids(const json& messages,
                                  std::unordered_set<std::string>& ids) {
    if (!messages.is_array()) {
        return;
    }
    for (const auto& message : messages) {
        if (!message.is_object() || !message.contains("tool_calls")
            || !message["tool_calls"].is_array()) {
            continue;
        }
        for (const auto& tool_call : message["tool_calls"]) {
            if (tool_call.is_object()) {
                std::string id = tool_call.value("id", "");
                if (!id.empty()) {
                    ids.insert(id);
                }
            }
        }
    }
}

static bool validate_function_call_outputs(const json& input,
                                           const json& ancestor_messages,
                                           std::string& error_message) {
    std::vector<std::string> call_ids;
    if (input.is_array()) {
        for (const auto& item : input) {
            if (!item.is_object()
                || item.value("type", "") != "function_call_output") {
                continue;
            }
            if (!item.contains("call_id") || !item["call_id"].is_string()
                || item["call_id"].get<std::string>().empty()) {
                error_message =
                    "function_call_output items require a non-empty call_id";
                return false;
            }
            if (!item.contains("output") || !item["output"].is_string()) {
                error_message =
                    "function_call_output items require a string output";
                return false;
            }
            call_ids.push_back(item["call_id"].get<std::string>());
        }
    }

    if (call_ids.empty()) {
        return true;
    }

    std::unordered_set<std::string> known_call_ids;
    collect_tool_call_ids(ancestor_messages, known_call_ids);
    if (known_call_ids.empty()) {
        error_message =
            "function_call_output requires previous_response_id with a prior function_call";
        return false;
    }

    for (const auto& call_id : call_ids) {
        if (known_call_ids.find(call_id) == known_call_ids.end()) {
            error_message =
                "function_call_output call_id '" + call_id +
                "' does not match a prior function_call";
            return false;
        }
    }
    return true;
}

struct FunctionToolPolicy {
    bool expose_tools = true;
    bool parallel_tool_calls = true;
    std::string tool_choice = "auto";
    std::string named_tool;
};

static std::string function_tool_name(const json& tool) {
    if (!tool.is_object()) {
        return "";
    }
    if (tool.contains("function") && tool["function"].is_object()) {
        return tool["function"].value("name", "");
    }
    return tool.value("name", "");
}

static bool normalize_function_tool(const json& tool,
                                    json& normalized,
                                    std::string& error_message) {
    if (!tool.is_object() || tool.value("type", "") != "function") {
        error_message = "Function tool entries must be objects with type 'function'";
        return false;
    }

    if (tool.contains("function") && tool["function"].is_object()) {
        normalized = tool;
    } else {
        json function = json::object();
        if (tool.contains("name")) {
            function["name"] = tool["name"];
        }
        if (tool.contains("description")) {
            function["description"] = tool["description"];
        }
        function["parameters"] = tool.contains("parameters")
            ? tool["parameters"]
            : json::object();
        if (tool.contains("strict")) {
            function["strict"] = tool["strict"];
        }
        normalized = {
            {"type", "function"},
            {"function", function}
        };
    }

    json function = normalized.value("function", json::object());
    if (!function.contains("name") || !function["name"].is_string()
        || function["name"].get<std::string>().empty()) {
        error_message = "Function tools require a non-empty string 'name'";
        return false;
    }
    if (function.contains("description") && !function["description"].is_string()) {
        error_message = "Function tool 'description' must be a string";
        return false;
    }
    if (function.contains("parameters") && !function["parameters"].is_object()) {
        error_message = "Function tool 'parameters' must be an object";
        return false;
    }
    normalized["function"] = function;
    return true;
}

static bool function_tool_exists(const json& tools, const std::string& name) {
    if (!tools.is_array()) {
        return false;
    }
    for (const auto& tool : tools) {
        if (function_tool_name(tool) == name) {
            return true;
        }
    }
    return false;
}

static json select_function_tools_for_policy(const json& tools,
                                             const FunctionToolPolicy& policy) {
    if (!tools.is_array() || !policy.expose_tools) {
        return json::array();
    }
    if (policy.named_tool.empty()) {
        return tools;
    }

    json selected = json::array();
    for (const auto& tool : tools) {
        if (function_tool_name(tool) == policy.named_tool) {
            selected.push_back(tool);
            break;
        }
    }
    return selected;
}

static json flatten_function_tool_for_response(const json& tool) {
    json function = tool.value("function", json::object());
    json response_tool = {
        {"type", "function"},
        {"name", function.value("name", "")},
        {"parameters", function.value("parameters", json::object())}
    };
    if (function.contains("description")) {
        response_tool["description"] = function["description"];
    }
    if (function.contains("strict")) {
        response_tool["strict"] = function["strict"];
    }
    return response_tool;
}

static json flatten_function_tools_for_response(const json& tools) {
    json response_tools = json::array();
    if (!tools.is_array()) {
        return response_tools;
    }
    for (const auto& tool : tools) {
        response_tools.push_back(flatten_function_tool_for_response(tool));
    }
    return response_tools;
}

static json response_tool_choice_for_policy(const FunctionToolPolicy& policy) {
    if (!policy.named_tool.empty()) {
        return {
            {"type", "function"},
            {"name", policy.named_tool}
        };
    }
    return policy.tool_choice;
}

static void attach_function_tool_response_fields(
    json& response_obj,
    const json& tools,
    const FunctionToolPolicy& policy,
    bool has_function_tools) {
    if (!has_function_tools) {
        return;
    }
    response_obj["tools"] = flatten_function_tools_for_response(tools);
    response_obj["tool_choice"] = response_tool_choice_for_policy(policy);
    response_obj["parallel_tool_calls"] = policy.parallel_tool_calls;
}

static bool parse_function_tool_policy(const json& body,
                                       const json& function_tools,
                                       FunctionToolPolicy& policy,
                                       std::string& error_message,
                                       std::string& error_param) {
    if (body.contains("parallel_tool_calls")
        && !body["parallel_tool_calls"].is_null()) {
        if (!body["parallel_tool_calls"].is_boolean()) {
            error_message = "invalid value for 'parallel_tool_calls' - expected boolean";
            error_param = "parallel_tool_calls";
            return false;
        }
        policy.parallel_tool_calls =
            body["parallel_tool_calls"].get<bool>();
    }

    if (!body.contains("tool_choice") || body["tool_choice"].is_null()) {
        return true;
    }

    const json& choice = body["tool_choice"];
    if (choice.is_string()) {
        std::string value = choice.get<std::string>();
        if (value == "none") {
            policy.tool_choice = value;
            policy.expose_tools = false;
            return true;
        }
        if (value == "required" && function_tools.empty()) {
            error_message =
                "tool_choice 'required' requires at least one function tool";
            error_param = "tool_choice";
            return false;
        }
        if (value == "auto" || value == "required") {
            policy.tool_choice = value;
            return true;
        }
        error_message = "invalid value for 'tool_choice'";
        error_param = "tool_choice";
        return false;
    }

    if (choice.is_object() && choice.value("type", "") == "function") {
        std::string name = choice.value("name", "");
        if (name.empty() && choice.contains("function")
            && choice["function"].is_object()) {
            name = choice["function"].value("name", "");
        }
        if (name.empty() || !function_tool_exists(function_tools, name)) {
            error_message =
                "tool_choice references a function that is not present in tools";
            error_param = "tool_choice";
            return false;
        }
        policy.tool_choice = "function";
        policy.named_tool = name;
        return true;
    }

    error_message = "invalid value for 'tool_choice'";
    error_param = "tool_choice";
    return false;
}

static std::string append_function_tool_policy_instructions(
    const std::string& instructions,
    const FunctionToolPolicy& policy,
    bool has_function_tools) {
    if (!has_function_tools || !policy.expose_tools) {
        return instructions;
    }

    std::string result = instructions;
    auto append_line = [&result](const std::string& line) {
        if (!result.empty()) {
            result += "\n";
        }
        result += line;
    };

    if (policy.tool_choice == "required") {
        append_line(
            "For this response, you MUST call at least one provided function. "
            "Your entire assistant response must be only valid "
            "<tool_call>...</tool_call> block(s); do not answer in natural "
            "language.");
    } else if (!policy.named_tool.empty()) {
        append_line(
            "For this response, you MUST call exactly the function named '" +
            policy.named_tool + "'. Your entire assistant response must be "
            "only a valid <tool_call>...</tool_call> block; do not answer in "
            "natural language.");
    }
    if (!policy.parallel_tool_calls) {
        append_line("Call at most one function in this response.");
    }
    return result;
}

static void apply_function_tool_policy(StandardResponse& result,
                                       const FunctionToolPolicy& policy) {
    if (!result.content.value_or("").empty()) {
        result.content = ResponsesUtils::strip_tool_call_protocol_text(
            result.content.value());
    }
    if (!result.tool_calls.has_value()
        || !result.tool_calls.value().is_array()
        || result.tool_calls.value().empty()) {
        return;
    }
    if (!policy.expose_tools) {
        result.tool_calls.reset();
        if (result.finish_reason == "tool_calls") {
            result.finish_reason = "stop";
        }
        return;
    }

    json filtered = json::array();
    for (const auto& tool_call : result.tool_calls.value()) {
        const std::string name =
            tool_call.value("function", json::object()).value("name", "");
        if (!policy.named_tool.empty() && name != policy.named_tool) {
            LOG_WARN("[ResponsesController] Dropping tool call that violates "
                     "tool_choice: expected=" << policy.named_tool
                     << " actual=" << name);
            continue;
        }
        filtered.push_back(tool_call);
        if (!policy.parallel_tool_calls) {
            break;
        }
    }

    if (filtered.empty()) {
        result.tool_calls.reset();
        if (result.finish_reason == "tool_calls") {
            result.finish_reason = "stop";
        }
        return;
    }

    result.tool_calls = filtered;
    result.finish_reason = "tool_calls";
}

static void prepend_system_message(json& messages,
                                   const std::string& instructions) {
    if (instructions.empty()) {
        return;
    }
    json with_system = json::array();
    with_system.push_back({{"role", "system"}, {"content", instructions}});
    if (messages.is_array()) {
        for (const auto& message : messages) {
            with_system.push_back(message);
        }
    }
    messages = std::move(with_system);
}

static std::optional<int> parse_max_output_tokens(const json& body) {
    if (body.contains("max_output_tokens")
        && !body["max_output_tokens"].is_null()) {
        return body["max_output_tokens"].get<int>();
    }
    return std::nullopt;
}

// Builds the qai_forge SDK request via a JSON body + from_json(), rather
// than setting struct fields directly, so reasoning_summary/
// reasoning_max_tokens are included in the JSON for forward compatibility
// even though CreateChatCompletionRequest::from_json() does not yet parse
// them into any struct field.
static CreateChatCompletionRequest make_forge_request(
    const json& body,
    const std::string& model,
    const json& request_messages,
    const std::string& instructions,
    const std::optional<std::string>& reasoning_effort,
    const std::string& reasoning_summary,
    std::optional<int> reasoning_max_tokens,
    const json& function_tools,
    bool has_function_tools,
    std::optional<int> max_completion_tokens,
    std::optional<std::string> user = std::nullopt) {
    json sdk_messages = request_messages;
    prepend_system_message(sdk_messages, instructions);

    json sdk_body = {
        {"model", model},
        {"messages", sdk_messages},
        {"stream", false}
    };
    if (reasoning_effort.has_value()) {
        sdk_body["reasoning_effort"] = reasoning_effort.value();
    }
    if (max_completion_tokens.has_value()) {
        sdk_body["max_completion_tokens"] = max_completion_tokens.value();
    }
    if (body.contains("temperature") && !body["temperature"].is_null()) {
        sdk_body["temperature"] = body["temperature"];
    }
    if (body.contains("top_p") && !body["top_p"].is_null()) {
        sdk_body["top_p"] = body["top_p"];
    }
    if (!reasoning_summary.empty()) {
        sdk_body["reasoning_summary"] = reasoning_summary;
    }
    if (reasoning_max_tokens.has_value()) {
        sdk_body["reasoning_max_tokens"] = reasoning_max_tokens.value();
    }
    if (has_function_tools) {
        sdk_body["tools"] = function_tools;
    }
    if (user.has_value()) {
        sdk_body["user"] = user.value();
    }
    return CreateChatCompletionRequest::from_json(sdk_body);
}

static HttpResponsePtr make_json_response(const json& body,
                                           HttpStatusCode status_code) {
    auto resp = HttpResponse::newHttpResponse();
    resp->setStatusCode(status_code);
    resp->addHeader("Content-Type", "application/json; charset=utf-8");
    resp->setBody(body.dump());
    return resp;
}

static HttpResponsePtr make_error_response(int status_code, const std::string& message,
                                            const std::string& error_type = "server_error",
                                            const std::string& param = "",
                                            const std::string& code = "") {
    json error_body = {
        {"error", {
            {"message", message},
            {"type", error_type},
            {"param", param.empty() ? json(nullptr) : json(param)},
            {"code", code.empty() ? json(nullptr) : json(code)}
        }}
    };
    return make_json_response(
        error_body,
        static_cast<HttpStatusCode>(status_code));
}

static HttpResponsePtr make_invalid_previous_response_id_response() {
    return make_error_response(
        400,
        "invalid previous_response_id",
        "invalid_request_error",
        "previous_response_id");
}

static HttpResponsePtr make_invalid_reasoning_response() {
    return make_error_response(
        400,
        "invalid or unsupported reasoning parameter",
        "invalid_request_error",
        "reasoning",
        "invalid_reasoning");
}

// Maps a GenAIException's GenAIErrorCode to the string the OpenAI-compatible
// error envelope's "error.code" field expects. Mirrors grpc_util::MapErrorCode
// (GrpcErrorMapping.cpp), which does the equivalent switch for the gRPC side.
// Only context_length_exceeded has a client-recognized string today; every
// other category leaves "code" null, same as the rest of this file already
// does for errors raised outside TokenBudgetUtils.
static std::string genai_error_code_to_string(GenAIErrorCode code) {
    switch (code) {
        case GenAIErrorCode::CONTEXT_LENGTH_EXCEEDED:
            return ResponsesConstants::ERROR_CODE_CONTEXT_LENGTH_EXCEEDED;
        default:
            return "";
    }
}

static std::optional<json> get_stored_cancelled_response_object(
    const std::string& response_id) {
    std::optional<StoredResponse> stored =
        ResponseStore::getInstance().getResponse(response_id);
    if (!stored.has_value()
        || stored->status != StoredResponseStatus::Cancelled
        || !stored->response_object.is_object()) {
        return std::nullopt;
    }
    return stored->response_object;
}

// ─────────────────────────────────────────────────────────────────────────────
// POST /v1/responses — Create a response
// ─────────────────────────────────────────────────────────────────────────────
void ResponsesController::createResponse(
    const HttpRequestPtr& req,
    std::function<void(const HttpResponsePtr&)>&& callback) {

    // Parse request body
    json body;
    try {
        body = json::parse(req->getBody());
    } catch (...) {
        callback(make_error_response(400, "Invalid JSON body", "invalid_request_error"));
        return;
    }

    // Validate required fields
    if (!body.contains("model") || !body.contains("input")) {
        callback(make_error_response(400, "Missing required fields: 'model' and 'input'",
                                     "invalid_request_error"));
        return;
    }

    std::string model              = body.value("model", "");
    bool        streaming          = body.value("stream", false);
    std::string system_prompt      = body.value("instructions", "");
    std::string previous_response_id;
    if (body.contains("previous_response_id")) {
        if (body["previous_response_id"].is_null()
            || !body["previous_response_id"].is_string()) {
            callback(make_invalid_previous_response_id_response());
            return;
        }
        previous_response_id = body["previous_response_id"].get<std::string>();
    }

    // ── Parse reasoning parameters ────────────────────────────────────────────
    std::optional<std::string> reasoning_effort;
    if (!parse_reasoning_effort(body, reasoning_effort)) {
        callback(make_invalid_reasoning_response());
        return;
    }
    std::string reasoning_summary;
    std::optional<int> reasoning_max_tokens;
    parse_reasoning_summary_and_max_tokens(
        body, reasoning_summary, reasoning_max_tokens);

    // ── Tool type analysis ────────────────────────────────────────────────────
    bool has_mcp_tools      = false;
    bool has_function_tools = false;

    std::vector<McpToolRequest> mcp_requests;
    json function_tools = json::array();

    if (body.contains("tools") && !body["tools"].is_null()
        && !body["tools"].is_array()) {
        callback(make_error_response(
            400,
            "invalid value for 'tools' - expected array",
            "invalid_request_error",
            "tools"));
        return;
    }

    if (body.contains("tools") && body["tools"].is_array()) {
        for (const auto& tool : body["tools"]) {
            std::string tool_type = tool.value("type", "");

            if (tool_type == "mcp") {
                has_mcp_tools = true;
                // Parsed below via extract_mcp_tool_requests()
            } else if (tool_type == "function") {
                json normalized_tool;
                std::string error_message;
                if (!normalize_function_tool(
                        tool, normalized_tool, error_message)) {
                    callback(make_error_response(
                        400,
                        error_message,
                        "invalid_request_error",
                        "tools"));
                    return;
                }
                has_function_tools = true;
                function_tools.push_back(normalized_tool);
            } else if (tool_type == "web_search") {
                // Map OpenAI built-in web_search → native tool (if registered).
                // No HTTP 400 — if a web_search native tool is registered it
                // will be included; if not, the model simply won't see it.
                has_mcp_tools = true;
                McpToolRequest web_req;
                web_req.server_label  = "native";
                web_req.allowed_tools = {"web_search"};
                mcp_requests.push_back(web_req);
            } else if (tool_type == "file_search" || tool_type == "code_interpreter") {
                callback(make_error_response(400,
                    "Built-in tool '" + tool_type + "' is not available on-device. "
                    "Use 'function' or 'mcp' tool types.",
                    "invalid_request_error"));
                return;
            }
        }

        if (has_mcp_tools) {
            // Merge any {type:"mcp"} entries from the body into mcp_requests,
            // avoiding duplicates with entries already added (e.g. web_search).
            for (const auto& r : ResponsesUtils::extract_mcp_tool_requests(body["tools"])) {
                bool already_present = false;
                for (const auto& existing : mcp_requests) {
                    if (existing.server_label == r.server_label) {
                        already_present = true;
                        break;
                    }
                }
                if (!already_present) mcp_requests.push_back(r);
            }
        }
    }

    FunctionToolPolicy function_tool_policy;
    std::string policy_error;
    std::string policy_param;
    if (!parse_function_tool_policy(
            body,
            function_tools,
            function_tool_policy,
            policy_error,
            policy_param)) {
        callback(make_error_response(
            400,
            policy_error,
            "invalid_request_error",
            policy_param));
        return;
    }
    json function_tools_for_request =
        select_function_tools_for_policy(function_tools, function_tool_policy);
    bool expose_function_tools =
        has_function_tools && !function_tools_for_request.empty();

    // ── Auto-inject native tools ──────────────────────────────────────────────
    // Native tools are only auto-injected after an explicit MCP/built-in tool
    // request has selected the MCP path. Function-only requests must remain on
    // the standard ResponseStore-backed path because the client executes them.
    {
        auto& native_reg = NativeToolRegistry::getInstance();
        auto& mcp_reg    = McpClientRegistry::getInstance();

        if (has_mcp_tools && native_reg.hasTools()
            && mcp_reg.hasServer("native")) {
            bool has_native = false;
            for (const auto& r : mcp_requests) {
                if (r.server_label == "native") { has_native = true; break; }
            }
            if (!has_native) {
                McpToolRequest native_req;
                native_req.server_label = "native";
                // allowed_tools empty = all native tools included
                mcp_requests.push_back(native_req);
            }
            has_mcp_tools = true;
        }
    }

    json request_messages = ResponsesUtils::input_to_messages(body["input"], "");
    if (request_messages.empty()) {
        callback(make_error_response(400, "Input produced no messages", "invalid_request_error"));
        return;
    }

    std::optional<int> requested_max_output_tokens;
    std::optional<std::string> previous_response_user;
    if (!previous_response_id.empty()) {
        previous_response_user = previous_response_id;
    }

    CreateChatCompletionRequest mcp_request;
    try {
        requested_max_output_tokens = parse_max_output_tokens(body);
        mcp_request = make_forge_request(
            body,
            model,
            request_messages,
            system_prompt,
            reasoning_effort,
            reasoning_summary,
            reasoning_max_tokens,
            json::array(),
            false,
            requested_max_output_tokens,
            previous_response_user);
    } catch (const std::exception& e) {
        callback(make_error_response(400,
            std::string("Request parsing error: ") + e.what(), "invalid_request_error"));
        return;
    }

    json metadata = json::object();
    if (body.contains("metadata") && !body["metadata"].is_null()) {
        if (!body["metadata"].is_object()) {
            callback(make_error_response(
                400,
                "invalid value for 'metadata' - expected object",
                "invalid_request_error",
                "metadata"));
            return;
        }
        metadata = body["metadata"];
    }

    std::string response_id = ResponsesUtils::generate_response_id();
    LOG_INFO("[ResponsesController] Create response: response=" << response_id
             << " model=" << model
             << " stream=" << (streaming ? "true" : "false")
             << " previous=" << previous_response_id
             << " has_mcp=" << (has_mcp_tools ? "true" : "false")
             << " has_function_tools=" << (has_function_tools ? "true" : "false"));

    auto& config_mgr = ModelConfigManager::getInstance();
    if (model.empty() || !config_mgr.validateModel(model)) {
        callback(make_error_response(
            404,
            "Model '" + model + "' not found. Check /v1/models for available models.",
            "invalid_request_error",
            "model"));
        return;
    }
    if (ResponsesUtils::contains_input_audio(body["input"])) {
        callback(make_error_response(
            400,
            "Responses API audio input is not supported in V1.",
            "invalid_request_error",
            "",
            "unsupported_modality"));
        return;
    }

    // ── MCP path ──────────────────────────────────────────────────────────────
    if (has_mcp_tools) {
        LOG_INFO("[ResponsesController] Routing through MCP loop: response="
                 << response_id << " model=" << model
                 << " mcp_server_count=" << mcp_requests.size()
                 << " stream=" << (streaming ? "true" : "false"));
        auto& registry = McpClientRegistry::getInstance();

        // Validate that all requested MCP servers are registered
        for (const auto& mcp_req : mcp_requests) {
            if (!mcp_req.server_label.empty() && !registry.hasServer(mcp_req.server_label)) {
                callback(make_error_response(400,
                    "MCP server '" + mcp_req.server_label + "' is not registered. "
                    "Check mcp_servers.json configuration.",
                    "invalid_request_error"));
                return;
            }
        }

        // Aggregate MCP tools (translated to function format)
        json mcp_function_tools = json::array();
        for (const auto& mcp_req : mcp_requests) {
            json server_tools = registry.getAllTools(mcp_req.server_label,
                                                      mcp_req.allowed_tools);
            for (const auto& t : server_tools) {
                mcp_function_tools.push_back(t);
            }
        }

        // Also include any explicit function tools from the request
        for (const auto& ft : function_tools) {
            mcp_function_tools.push_back(ft);
        }

        // Read max_iterations from env
        const char* max_iter_env = std::getenv("RESPONSES_MCP_MAX_ITERATIONS");
        int max_iterations = max_iter_env ? std::stoi(max_iter_env) : 10;

        ResponseStore& store = ResponseStore::getInstance();
        BuildCandidateResult walk =
            store.buildCandidateMessages(previous_response_id, request_messages);
        if (!walk.ok) {
            callback(common::errors::makeErrorResponse(GenAIException(
                walk.error_code,
                walk.error_message,
                std::string("previous_response_id"))));
            return;
        }
        BeginResponseResult begin = store.beginResponse(
            response_id,
            model,
            previous_response_id,
            ResponsesUtils::normalize_input_items(response_id, body["input"]),
            walk.current_request_messages,
            metadata);
        if (!begin.ok) {
            callback(common::errors::makeErrorResponse(GenAIException(
                begin.error_code,
                begin.error_message,
                std::string("previous_response_id"))));
            return;
        }

        if (config_mgr.supportsVision(model)) {
            mcp_request.messages = ResponsesUtils::build_vlm_runtime_messages(
                begin.current_request_messages,
                begin.ancestor_messages);
        } else {
            mcp_request.messages = combine_runtime_messages(
                ResponsesUtils::build_text_runtime_messages(
                    begin.ancestor_messages),
                ResponsesUtils::build_text_runtime_messages(
                    begin.current_request_messages));
        }
        prepend_system_message(mcp_request.messages, system_prompt);

        qai_forge::GenerateOptions mcp_options;
        mcp_options.response_id = response_id;
        mcp_options.session_id = begin.session_id;
        mcp_options.conversation = make_response_conversation_reference(
            begin, previous_response_id);
        if (current_turn_has_tool_response(begin.current_request_messages)
            && !previous_response_id.empty()) {
            mcp_options.previous_response_id = previous_response_id;
            mcp_options.tool_output_submission = true;
            mcp_options.allow_tool_chain_fallback = true;
        }

        try {
            if (streaming) {
                // ── MCP Streaming ─────────────────────────────────────────────
                auto resp = HttpResponse::newAsyncStreamResponse(
                    [mcp_request, mcp_function_tools, mcp_options, response_id, model,
                     max_iterations, previous_response_id,
                     metadata, begin_created_at = begin.created_at](
                         ResponseStreamPtr stream) {

                        auto emit_event = [&stream](const std::string& event_type,
                                                     const json& data) {
                            stream->send("event: " + event_type + "\n");
                            stream->send("data: " + data.dump() + "\n\n");
                            // Yield control to allow Drogon's event loop to flush the stream
                            std::this_thread::sleep_for(std::chrono::milliseconds(1));
                        };

                        // response.created
                        emit_event("response.created", {
                            {"type", "response.created"},
                            {"response", {
                                {"id",         response_id},
                                {"object",     "response"},
                                {"created_at", begin_created_at},
                                {"model",      model},
                                {"status",     "in_progress"},
                                {"output",     json::array()}
                            }}
                        });

                        // McpAgenticLoop emits output_item.added after the
                        // final message's actual output index is known.

                        McpLoopResult loop_result;
                        bool had_error = false;
                        std::string error_msg;
                        std::optional<GenAIErrorCode> error_code;

                        try {
                            auto& registry = McpClientRegistry::getInstance();
                            McpAgenticLoop loop(registry, max_iterations);

                            McpSseEmitter emitter = [&emit_event](
                                const std::string& event_type, const json& data) {
                                emit_event(event_type, data);
                            };

                            loop_result = loop.runStreaming(
                                mcp_request,
                                mcp_function_tools,
                                emitter,
                                response_id,
                                mcp_options);

                        } catch (const GenAIException& e) {
                            had_error = true;
                            error_msg = e.message;
                            error_code = e.code;
                        } catch (const std::exception& e) {
                            had_error = true;
                            error_msg = e.what();
                        }

                        if (!had_error) {
                            std::string final_text =
                                loop_result.final_response.content.value_or("");
                            int output_index = static_cast<int>(
                                loop_result.call_records.size());

                            emit_event("response.output_item.done", {
                                {"type",         "response.output_item.done"},
                                {"output_index", output_index},
                                {"item", {
                                    {"type",    "message"},
                                    {"id",      "msg_" + response_id},
                                    {"role",    "assistant"},
                                    {"content", {{{"type", "output_text"},
                                                  {"text", final_text}}}},
                                    {"status",  "completed"}
                                }}
                            });

                            json output = ResponsesUtils::build_output_array(
                                loop_result.final_response,
                                loop_result.call_records);

                            json response_obj = ResponsesUtils::build_response_object(
                                response_id,
                                model,
                                output,
                                loop_result.truncated
                                    ? "incomplete"
                                    : "completed",
                                loop_result.final_response.prompt_tokens,
                                loop_result.final_response.completion_tokens,
                                begin_created_at,
                                json(nullptr),
                                loop_result.truncated
                                    ? json({{"reason", "max_tool_calls"}})
                                    : json(nullptr),
                                previous_response_id,
                                metadata);
                            bool completed =
                                ResponseStore::getInstance().completeResponse(
                                    response_id,
                                    loop_result.generated_messages,
                                    output,
                                    response_obj,
                                    response_obj["usage"]);
                            if (completed) {
                                emit_event("response.completed", {
                                    {"type", "response.completed"},
                                    {"response", response_obj}
                                });
                            } else {
                                std::optional<json> cancelled_response =
                                    get_stored_cancelled_response_object(
                                        response_id);
                                if (cancelled_response.has_value()) {
                                    emit_event("response.cancelled", {
                                        {"type", "response.cancelled"},
                                        {"response", cancelled_response.value()}
                                    });
                                } else {
                                    emit_event("error", {
                                        {"type", "error"},
                                        {"code", "server_error"},
                                        {"message",
                                         "Response completion could not be stored"}
                                    });
                                }
                            }
                        } else {
                            qai_forge::QaiForge::getInstance().cancel(response_id);
                            ResponseStore::getInstance().failResponse(
                                response_id,
                                make_store_error_object(
                                    "server_error", error_msg));
                            json code_value = error_code.has_value()
                                ? json(qai_forge::errors::wireCodeFor(error_code.value()))
                                : json("server_error");
                            emit_event("error", {
                                {"type",    "error"},
                                {"code",    code_value},
                                {"message", error_msg}
                            });
                        }

                        stream->send("data: [DONE]\n\n");
                        stream->close();
                    }
                );
                resp->setContentTypeString("text/event-stream");
                resp->addHeader("Cache-Control", "no-cache");
                resp->addHeader("Connection", "keep-alive");
                callback(resp);

            } else {
                // ── MCP Non-streaming ─────────────────────────────────────────
                // Run the MCP loop on a background thread: it blocks
                // for the whole tool-call cycle, unlike generate().
                auto* loop_event =
                    trantor::EventLoop::getEventLoopOfCurrentThread();
                std::thread([mcp_request, mcp_function_tools, response_id,
                             mcp_options, model, previous_response_id,
                             metadata, max_iterations,
                             begin_created_at = begin.created_at,
                             loop_event, callback]() mutable {
                    HttpResponsePtr response;
                    try {
                        McpAgenticLoop loop(
                            McpClientRegistry::getInstance(), max_iterations);
                        McpLoopResult loop_result =
                            loop.run(
                                mcp_request,
                                mcp_function_tools,
                                response_id,
                                mcp_options);

                        json output = ResponsesUtils::build_output_array(
                            loop_result.final_response, loop_result.call_records);
                        json response_obj = ResponsesUtils::build_response_object(
                            response_id, model, output,
                            loop_result.truncated ? "incomplete" : "completed",
                            loop_result.final_response.prompt_tokens,
                            loop_result.final_response.completion_tokens,
                            begin_created_at,
                            json(nullptr),
                            loop_result.truncated
                                ? json({{"reason", "max_tool_calls"}})
                                : json(nullptr),
                            previous_response_id,
                            metadata);
                        bool completed =
                            ResponseStore::getInstance().completeResponse(
                                response_id,
                                loop_result.generated_messages,
                                output,
                                response_obj,
                                response_obj["usage"]);
                        if (!completed) {
                            std::optional<json> cancelled_response =
                                get_stored_cancelled_response_object(
                                    response_id);
                            if (cancelled_response.has_value()) {
                                response = make_json_response(
                                    cancelled_response.value(), k200OK);
                            } else {
                                response = make_error_response(
                                    409,
                                    "Response completion could not be stored",
                                    "invalid_request_error");
                            }
                        } else {
                            response = make_json_response(response_obj, k200OK);
                        }
                    } catch (const GenAIException& e) {
                        qai_forge::QaiForge::getInstance().cancel(response_id);
                        bool failed = ResponseStore::getInstance().failResponse(
                            response_id,
                            make_store_error_object(
                                qai_forge::errors::httpStatusFor(e.code) >= 500
                                    ? "server_error"
                                    : "invalid_request_error",
                                e.message));
                        if (!failed) {
                            std::optional<json> cancelled_response =
                                get_stored_cancelled_response_object(
                                    response_id);
                            if (cancelled_response.has_value()) {
                                response = make_json_response(
                                    cancelled_response.value(), k200OK);
                            }
                        }
                        if (!response) {
                            response = common::errors::makeErrorResponse(e);
                        }
                    } catch (const std::exception& e) {
                        qai_forge::QaiForge::getInstance().cancel(response_id);
                        bool failed = ResponseStore::getInstance().failResponse(
                            response_id,
                            make_store_error_object(
                                "server_error", e.what()));
                        if (!failed) {
                            std::optional<json> cancelled_response =
                                get_stored_cancelled_response_object(
                                    response_id);
                            if (cancelled_response.has_value()) {
                                response = make_json_response(
                                    cancelled_response.value(), k200OK);
                            }
                        }
                        if (!response) {
                            response = make_error_response(500,
                                std::string("Internal server error: ") + e.what());
                        }
                    }
                    loop_event->queueInLoop([callback, response]() {
                        callback(response);
                    });
                }).detach();
            }

        } catch (const GenAIException& e) {
            qai_forge::QaiForge::getInstance().cancel(response_id);
            store.failResponse(
                response_id,
                make_store_error_object(
                    qai_forge::errors::httpStatusFor(e.code) >= 500
                        ? "server_error"
                        : "invalid_request_error",
                    e.message));
            callback(common::errors::makeErrorResponse(e));
        } catch (const std::exception& e) {
            qai_forge::QaiForge::getInstance().cancel(response_id);
            store.failResponse(
                response_id,
                make_store_error_object("server_error", e.what()));
            callback(make_error_response(500,
                std::string("Internal server error: ") + e.what()));
        }
        return;
    }

    // ── Standard (non-MCP) path ───────────────────────────────────────────────
    std::string base_system_prompt = system_prompt.empty()
        ? std::string(ResponsesConstants::DEFAULT_SYSTEM_PROMPT)
        : system_prompt;
    std::string effective_system_prompt = base_system_prompt;
    json input_items =
        ResponsesUtils::normalize_input_items(response_id, body["input"]);
    json tools_for_budget = expose_function_tools
        ? function_tools_for_request
        : json::array();

    ResponseStore& store = ResponseStore::getInstance();
    const bool is_vlm = config_mgr.supportsVision(model);
    const bool uses_private_genie_memory =
        !is_vlm && config_mgr.getRuntime(model) == "genie";
    std::optional<int> resolved_max_output_tokens =
        requested_max_output_tokens;
    BuildCandidateResult walk =
        store.buildCandidateMessages(previous_response_id, request_messages);
    if (!walk.ok) {
            callback(common::errors::makeErrorResponse(GenAIException(
                walk.error_code,
                walk.error_message,
                std::string("previous_response_id"))));
        return;
    }
    std::string function_output_error;
    if (!validate_function_call_outputs(
            body["input"],
            walk.ancestor_messages,
            function_output_error)) {
        callback(make_error_response(
            400,
            function_output_error,
            "invalid_request_error",
            "input"));
        return;
    }
    effective_system_prompt = append_function_tool_policy_instructions(
        effective_system_prompt,
        function_tool_policy,
        expose_function_tools);

    json budget_ancestor_messages = json::array();
    json budget_current_messages = json::array();
    if (!is_vlm) {
        budget_ancestor_messages =
            ResponsesUtils::build_text_runtime_messages(walk.ancestor_messages);
        budget_current_messages =
            ResponsesUtils::build_text_runtime_messages(
                walk.current_request_messages);
        if (uses_private_genie_memory) {
            if (!resolved_max_output_tokens.has_value()) {
                resolved_max_output_tokens =
                    TokenBudgetUtils::default_max_output_tokens(
                        config_mgr.getContextSize(model));
            }
        } else if (!resolved_max_output_tokens.has_value()
                   || resolved_max_output_tokens ==
                       requested_max_output_tokens) {
            TokenBudgetUtils::ContextBudgetResult budget =
                TokenBudgetUtils::resolve_context_budget(
                    model,
                    budget_ancestor_messages,
                    budget_current_messages,
                    effective_system_prompt,
                    tools_for_budget,
                    requested_max_output_tokens);
            if (!budget.ok) {
                    callback(common::errors::makeErrorResponse(GenAIException(
                        budget.error_code,
                        budget.error_message,
                        budget.error_param)));
                return;
            }
            resolved_max_output_tokens =
                budget.resolved_max_output_tokens;
        }
    }

    BeginResponseResult begin = store.beginResponse(
        response_id,
        model,
        previous_response_id,
        input_items,
        walk.current_request_messages,
        metadata);
    if (!begin.ok) {
            callback(common::errors::makeErrorResponse(GenAIException(
                begin.error_code,
                begin.error_message,
                std::string("previous_response_id"))));
        return;
    }

    json runtime_request_messages;
    if (is_vlm) {
        runtime_request_messages = ResponsesUtils::build_vlm_runtime_messages(
            begin.current_request_messages,
            begin.ancestor_messages);
    } else {
        runtime_request_messages = combine_runtime_messages(
            ResponsesUtils::build_text_runtime_messages(
                begin.ancestor_messages),
            ResponsesUtils::build_text_runtime_messages(
                begin.current_request_messages));
    }

    CreateChatCompletionRequest standard_request;
    try {
        standard_request = make_forge_request(
            body,
            model,
            runtime_request_messages,
            effective_system_prompt,
            reasoning_effort,
            reasoning_summary,
            reasoning_max_tokens,
            function_tools_for_request,
            expose_function_tools,
            is_vlm ? requested_max_output_tokens : resolved_max_output_tokens);
    } catch (const std::exception& e) {
        json error_obj = make_store_error_object(
            "invalid_request_error",
            std::string("Request parsing error: ") + e.what());
        store.failResponse(response_id, error_obj);
        callback(make_error_response(
            400,
            std::string("Request parsing error: ") + e.what(),
            "invalid_request_error"));
        return;
    }

    qai_forge::GenerateOptions invoke_options;
    invoke_options.response_id = response_id;
    invoke_options.session_id = begin.session_id;
    invoke_options.conversation = make_response_conversation_reference(
        begin, previous_response_id);
    if (current_turn_has_tool_response(begin.current_request_messages)
        && !previous_response_id.empty()) {
        invoke_options.previous_response_id = previous_response_id;
        invoke_options.tool_output_submission = true;
        invoke_options.allow_tool_chain_fallback = true;
    }

    std::optional<StoredResponse> pre_submit = store.getResponse(response_id);
    if (!pre_submit.has_value()
        || pre_submit->status != StoredResponseStatus::InProgress) {
        json response_obj = pre_submit.has_value()
            ? pre_submit->response_object
            : json::object();
        auto resp = make_json_response(
            response_obj,
            pre_submit.has_value() ? k200OK : k404NotFound);
        callback(resp);
        return;
    }

    LOG_INFO("[ResponsesController] Routing through standard path: response="
             << response_id << " model=" << model
             << " stream=" << (streaming ? "true" : "false"));

    if (streaming) {
        try {
            // ── Streaming: emit Responses API SSE events ──────────────────────
            auto resp = HttpResponse::newAsyncStreamResponse(
                [standard_request, invoke_options, response_id, model,
                 previous_response_id, metadata,
                 function_tool_policy, function_tools, has_function_tools,
                 expose_function_tools,
                 begin_created_at = begin.created_at](ResponseStreamPtr stream) {
                // Convert unique_ptr to shared_ptr so callbacks can keep stream alive
                auto shared_stream = std::shared_ptr<ResponseStream>(std::move(stream));

                // send() only reports a closed connection once the IO loop
                // processes the close event; best-effort disconnect check.
                auto cancelled = std::make_shared<std::atomic<bool>>(false);
                auto trySend = [shared_stream, cancelled, response_id](
                                   const std::string& data) {
                    if (cancelled->load()) return;
                    if (!shared_stream->send(data) && !cancelled->exchange(true)) {
                        qai_forge::QaiForge::getInstance().cancel(response_id);
                    }
                };

                // Create emit_event as a shared function that can be captured in callbacks
                auto emit_event = [trySend](const std::string& event_type,
                                             const json& data) {
                    trySend("event: " + event_type + "\n");
                    trySend("data: " + data.dump() + "\n\n");
                    // Yield control to allow Drogon's event loop to flush the stream
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                };

                    // response.created event
                    emit_event("response.created", {
                        {"type", "response.created"},
                        {"response", {
                            {"id",         response_id},
                            {"object",     "response"},
                            {"created_at", begin_created_at},
                            {"model",      model},
                            {"status",     "in_progress"},
                            {"output",     json::array()}
                        }}
                    });

                    const int message_output_index = 0;

                    if (!expose_function_tools) {
                        // response.output_item.added
                        emit_event("response.output_item.added", {
                            {"type",         "response.output_item.added"},
                            {"output_index", message_output_index},
                            {"item", {
                                {"type",    "message"},
                                {"id",      "msg_" + response_id},
                                {"role",    "assistant"},
                                {"content", json::array()},
                                {"status",  "in_progress"}
                            }}
                        });

                        // response.content_part.added
                        emit_event("response.content_part.added", {
                            {"type",          "response.content_part.added"},
                            {"output_index",  message_output_index},
                            {"content_index", 0},
                            {"part",          {{"type", "output_text"}, {"text", ""}}}
                        });
                    }

                    // Re-enable streaming for the SDK call
                    CreateChatCompletionRequest streaming_req = standard_request;
                    streaming_req.stream = true;

                        // Use shared state for async callbacks
                        auto shared_full_text = std::make_shared<std::string>();
                        auto shared_callback_count = std::make_shared<int>(0);

                        try {
                            LOG_INFO("[ResponsesController] Starting generateStream: response="
                                     << response_id << " expose_function_tools="
                                     << (expose_function_tools ? "true" : "false"));

                            // Use new async API - callbacks will handle completion
                            qai_forge::StreamCallbacks callbacks;

                            callbacks.onToken = [trySend, expose_function_tools,
                                                message_output_index,
                                                shared_full_text,
                                                shared_callback_count](const StreamChunk& chunk) {
                            (*shared_callback_count)++;

                            if (chunk.content_delta.has_value()
                                && !chunk.content_delta.value().empty()) {
                                *shared_full_text += chunk.content_delta.value();

                                if (!expose_function_tools) {
                                    trySend("event: response.output_text.delta\n");
                                    trySend("data: " + json({
                                        {"type",          "response.output_text.delta"},
                                        {"output_index",  message_output_index},
                                        {"content_index", 0},
                                        {"delta",         chunk.content_delta.value()}
                                    }).dump() + "\n\n");
                                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                                }
                            }
                            if (chunk.reasoning_content.has_value()
                                && !chunk.reasoning_content.value().empty()) {
                                trySend("event: response.reasoning.delta\n");
                                trySend("data: " + json({
                                    {"type",         "response.reasoning.delta"},
                                    {"output_index", message_output_index},
                                    {"delta",        chunk.reasoning_content.value()}
                                }).dump() + "\n\n");
                                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                            }
                        };

                        callbacks.onComplete = [shared_stream, trySend, response_id, model,
                                               previous_response_id, metadata, function_tool_policy,
                                               function_tools, has_function_tools, expose_function_tools,
                                               begin_created_at,
                                               message_output_index,
                                               shared_full_text](
                                                   const StandardResponse& response) {
                            LOG_INFO("[ResponsesController] generateStream completed: response=" << response_id);

                            auto emit_event = [trySend](const std::string& event_type, const json& data) {
                                trySend("event: " + event_type + "\n");
                                trySend("data: " + data.dump() + "\n\n");
                                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                            };

                            auto emit_cancelled_if_stored = [&]() {
                                std::optional<json> cancelled_response =
                                    get_stored_cancelled_response_object(response_id);
                                if (!cancelled_response.has_value()) {
                                    return false;
                                }
                                emit_event("response.cancelled", {
                                    {"type", "response.cancelled"},
                                    {"response", cancelled_response.value()}
                                });
                                return true;
                            };

                            if (!emit_cancelled_if_stored()) {
                                StandardResponse result = response;
                                apply_function_tool_policy(result, function_tool_policy);
                                json output =
                                    ResponsesUtils::build_output_array(result, {});

                                if (expose_function_tools) {
                                    for (std::size_t i = 0; i < output.size(); ++i) {
                                        const json& item = output[i];
                                        emit_event("response.output_item.added", {
                                            {"type", "response.output_item.added"},
                                            {"output_index", i},
                                            {"item", item}
                                        });
                                        if (item.value("type", "") == "message"
                                            && item.contains("content")
                                            && item["content"].is_array()
                                            && !item["content"].empty()) {
                                            const json& part = item["content"][0];
                                            std::string text = part.value("text", "");
                                            emit_event("response.content_part.added", {
                                                {"type", "response.content_part.added"},
                                                {"output_index", i},
                                                {"content_index", 0},
                                                {"part", part}
                                            });
                                            emit_event("response.output_text.delta", {
                                                {"type", "response.output_text.delta"},
                                                {"output_index", i},
                                                {"content_index", 0},
                                                {"delta", text}
                                            });
                                            emit_event("response.output_text.done", {
                                                {"type", "response.output_text.done"},
                                                {"output_index", i},
                                                {"content_index", 0},
                                                {"text", text}
                                            });
                                        }
                                        emit_event("response.output_item.done", {
                                            {"type", "response.output_item.done"},
                                            {"output_index", i},
                                            {"item", item}
                                        });
                                    }
                                } else {
                                    std::string clean_full_text =
                                        ResponsesUtils::strip_tool_call_protocol_text(*shared_full_text);
                                    emit_event("response.output_text.done", {
                                        {"type",          "response.output_text.done"},
                                        {"output_index",  message_output_index},
                                        {"content_index", 0},
                                        {"text",          clean_full_text}
                                    });

                                    emit_event("response.output_item.done", {
                                        {"type",         "response.output_item.done"},
                                        {"output_index", message_output_index},
                                        {"item", {
                                            {"type",    "message"},
                                            {"id",      "msg_" + response_id},
                                            {"role",    "assistant"},
                                            {"content", {{{"type", "output_text"},
                                                          {"text", clean_full_text}}}},
                                            {"status",  "completed"}
                                        }}
                                    });
                                }

                                const bool truncated =
                                    (result.finish_reason == "length");
                                json response_obj = ResponsesUtils::build_response_object(
                                    response_id, model, output,
                                    truncated ? "incomplete" : "completed",
                                    result.prompt_tokens, result.completion_tokens,
                                    begin_created_at, json(nullptr),
                                    truncated
                                        ? json({{"reason", "max_output_tokens"}})
                                        : json(nullptr),
                                    previous_response_id, metadata);
                                attach_function_tool_response_fields(
                                    response_obj, function_tools, function_tool_policy, has_function_tools);
                                add_reasoning_usage_details(response_obj, result);
                                bool completed = ResponseStore::getInstance().completeResponse(
                                    response_id, make_assistant_messages(result),
                                    output, response_obj, response_obj["usage"]);

                                if (!completed) {
                                    if (!emit_cancelled_if_stored()) {
                                        std::optional<StoredResponse> stored =
                                            ResponseStore::getInstance().getResponse(response_id);
                                        if (stored.has_value() && stored->response_object.is_object()) {
                                            response_obj = stored->response_object;
                                        }
                                        emit_event("response.completed", {
                                            {"type", "response.completed"},
                                            {"response", response_obj}
                                        });
                                    }
                                } else {
                                    emit_event("response.completed", {
                                        {"type", "response.completed"},
                                        {"response", response_obj}
                                    });
                                }
                            }

                            trySend("data: [DONE]\n\n");
                            shared_stream->close();
                        };

                        callbacks.onError = [shared_stream, trySend, response_id](const GenAIException& error) {
                            LOG_ERROR("[ResponsesController] generateStream error: response="
                                     << response_id << " error=" << error.message);

                            auto emit_event = [trySend](const std::string& event_type, const json& data) {
                                trySend("event: " + event_type + "\n");
                                trySend("data: " + data.dump() + "\n\n");
                                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                            };

                            auto emit_cancelled_if_stored = [&]() {
                                std::optional<json> cancelled_response =
                                    get_stored_cancelled_response_object(response_id);
                                if (!cancelled_response.has_value()) {
                                    return false;
                                }
                                emit_event("response.cancelled", {
                                    {"type", "response.cancelled"},
                                    {"response", cancelled_response.value()}
                                });
                                return true;
                            };

                            bool failed = ResponseStore::getInstance().failResponse(
                                response_id,
                                make_store_error_object(
                                    qai_forge::errors::httpStatusFor(error.code) >= 500
                                        ? "server_error" : "invalid_request_error",
                                    error.message));

                            if (!failed && emit_cancelled_if_stored()) {
                                // Already cancelled, don't emit error
                            } else {
                                emit_event("error", {
                                    {"type",    "error"},
                                    {"code",    qai_forge::errors::wireCodeFor(error.code)},
                                    {"message", error.message}
                                });
                            }

                            trySend("data: [DONE]\n\n");
                            shared_stream->close();
                        };

                        callbacks.onCancelled = [shared_stream, trySend, response_id]() {
                            LOG_INFO("[ResponsesController] generateStream cancelled: response=" << response_id);

                            auto emit_event = [trySend](const std::string& event_type, const json& data) {
                                trySend("event: " + event_type + "\n");
                                trySend("data: " + data.dump() + "\n\n");
                                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                            };

                            std::optional<json> cancelled_response =
                                get_stored_cancelled_response_object(response_id);
                            if (cancelled_response.has_value()) {
                                emit_event("response.cancelled", {
                                    {"type", "response.cancelled"},
                                    {"response", cancelled_response.value()}
                                });
                            }

                            trySend("data: [DONE]\n\n");
                            shared_stream->close();
                        };

                        // Submit async - returns immediately, callbacks handle completion
                        qai_forge::QaiForge::getInstance().generateStream(
                            streaming_req,
                            std::move(callbacks),
                            invoke_options);

                        LOG_INFO("[ResponsesController] generateStream submitted, returning from lambda: response=" << response_id);

                    } catch (const GenAIException& e) {
                        LOG_ERROR("[ResponsesController] Exception in generateStream setup: " << e.message);
                        emit_event("error", {
                            {"type",    "error"},
                            {"code",    qai_forge::errors::wireCodeFor(e.code)},
                            {"message", e.message}
                        });
                        trySend("data: [DONE]\n\n");
                        shared_stream->close();
                    } catch (const std::exception& e) {
                        LOG_ERROR("[ResponsesController] Exception in generateStream setup: " << e.what());
                        emit_event("error", {
                            {"type",    "error"},
                            {"code",    "server_error"},
                            {"message", e.what()}
                        });
                        trySend("data: [DONE]\n\n");
                        shared_stream->close();
                    }
                }
            );
            resp->addHeader("Content-Type", "text/event-stream");
            resp->addHeader("Cache-Control", "no-cache");
            resp->addHeader("Connection", "keep-alive");
            callback(resp);
        } catch (const GenAIException& e) {
            bool failed = store.failResponse(
                response_id,
                make_store_error_object(
                    qai_forge::errors::httpStatusFor(e.code) >= 500
                        ? "server_error" : "invalid_request_error",
                    e.message));
            if (!failed) {
                std::optional<json> cancelled_response =
                    get_stored_cancelled_response_object(response_id);
                if (cancelled_response.has_value()) {
                    callback(make_json_response(cancelled_response.value(), k200OK));
                    return;
                }
            }
            callback(common::errors::makeErrorResponse(e));
            return;
        } catch (const std::exception& e) {
            bool failed = store.failResponse(
                response_id,
                make_store_error_object(
                    "server_error",
                    std::string("Internal server error: ") + e.what()));
            if (!failed) {
                std::optional<json> cancelled_response =
                    get_stored_cancelled_response_object(response_id);
                if (cancelled_response.has_value()) {
                    callback(make_json_response(cancelled_response.value(), k200OK));
                    return;
                }
            }
            callback(make_error_response(500,
                std::string("Internal server error: ") + e.what()));
            return;
        }
        return;
    }

    // ── Non-streaming ───────────────────────────────────────────────────────
    // Run generate() on a background thread: it blocks for the full
    // duration of inference, which would otherwise pin a Drogon IO thread.
    auto* loop_event = trantor::EventLoop::getEventLoopOfCurrentThread();
    std::thread([standard_request, invoke_options, response_id, model,
                 previous_response_id, metadata, function_tool_policy,
                 function_tools, has_function_tools,
                 begin_created_at = begin.created_at, loop_event,
                 callback]() mutable {
        HttpResponsePtr response;
        try {
            StandardResponse result =
                qai_forge::QaiForge::getInstance().generate(
                    standard_request, invoke_options);
            apply_function_tool_policy(result, function_tool_policy);

            json output = ResponsesUtils::build_output_array(
                result, {});

            const bool truncated = (result.finish_reason == "length");
            json response_obj = ResponsesUtils::build_response_object(
                response_id, model, output,
                truncated ? "incomplete" : "completed",
                result.prompt_tokens, result.completion_tokens,
                begin_created_at, json(nullptr),
                truncated
                    ? json({{"reason", "max_output_tokens"}})
                    : json(nullptr),
                previous_response_id, metadata);
            attach_function_tool_response_fields(
                response_obj,
                function_tools,
                function_tool_policy,
                has_function_tools);

            add_reasoning_usage_details(response_obj, result);
            bool completed = ResponseStore::getInstance().completeResponse(
                response_id,
                make_assistant_messages(result),
                output,
                response_obj,
                response_obj["usage"]);
            if (!completed) {
                std::optional<StoredResponse> stored =
                    ResponseStore::getInstance().getResponse(response_id);
                if (stored.has_value()
                    && stored->response_object.is_object()) {
                    response_obj = stored->response_object;
                }
            }

            response = make_json_response(response_obj, k200OK);

        } catch (const GenAIException& e) {
            bool failed = ResponseStore::getInstance().failResponse(
                response_id,
                make_store_error_object(
                    qai_forge::errors::httpStatusFor(e.code) >= 500
                        ? "server_error" : "invalid_request_error",
                    e.message));
            if (!failed) {
                std::optional<json> cancelled_response =
                    get_stored_cancelled_response_object(response_id);
                if (cancelled_response.has_value()) {
                    response = make_json_response(cancelled_response.value(), k200OK);
                }
            }
            if (!response) {
                response = common::errors::makeErrorResponse(e);
            }
        } catch (const std::exception& e) {
            bool failed = ResponseStore::getInstance().failResponse(
                response_id,
                make_store_error_object(
                    "server_error",
                    std::string("Internal server error: ") + e.what()));
            if (!failed) {
                std::optional<json> cancelled_response =
                    get_stored_cancelled_response_object(response_id);
                if (cancelled_response.has_value()) {
                    response = make_json_response(cancelled_response.value(), k200OK);
                }
            }
            if (!response) {
                response = make_error_response(500,
                    std::string("Internal server error: ") + e.what());
            }
        }
        loop_event->queueInLoop([callback, response]() { callback(response); });
    }).detach();
}

// ─────────────────────────────────────────────────────────────────────────────
// GET /v1/responses/{response_id}
// ─────────────────────────────────────────────────────────────────────────────
void ResponsesController::getResponse(
    const HttpRequestPtr& req,
    std::function<void(const HttpResponsePtr&)>&& callback,
    const std::string& response_id) {

    RetrieveStreamParam stream =
        parse_retrieve_stream_param(req->getParameter("stream"));
    if (stream == RetrieveStreamParam::Enabled) {
        callback(make_error_response(
            400,
            "streaming is not supported for the retrieve endpoint",
            "invalid_request_error",
            "stream"));
        return;
    }
    if (stream == RetrieveStreamParam::Invalid) {
        callback(make_error_response(
            400,
            "invalid value for 'stream' - expected true/false/1/0",
            "invalid_request_error",
            "stream"));
        return;
    }

    const auto& params = req->getParameters();
    if (params.find("starting_after") != params.end()) {
        callback(make_error_response(
            400,
            "starting_after requires streaming, which is not supported for retrieve",
            "invalid_request_error",
            "starting_after"));
        return;
    }

    std::optional<StoredResponse> stored =
        ResponseStore::getInstance().getResponse(response_id);
    if (!stored.has_value()) {
        callback(make_error_response(
            404,
            "Response " + response_id + " not found",
            "invalid_request_error"));
        return;
    }

    json response_obj;
    if (stored->status == StoredResponseStatus::InProgress) {
        response_obj = ResponsesUtils::synthesize_in_progress(
            stored->response_id,
            stored->model,
            stored->created_at,
            stored->previous_response_id,
            stored->metadata);
    } else {
        response_obj = stored->response_object;
    }

    auto resp = make_json_response(response_obj, k200OK);
    callback(resp);
}

// ─────────────────────────────────────────────────────────────────────────────
// GET /v1/responses/{response_id}/input_items
// ─────────────────────────────────────────────────────────────────────────────
void ResponsesController::listInputItems(
    const HttpRequestPtr& req,
    std::function<void(const HttpResponsePtr&)>&& callback,
    const std::string& response_id) {

    int limit = 20;
    if (!parse_input_items_limit(req->getParameter("limit"), limit)) {
        callback(make_error_response(
            400,
            "invalid value for 'limit' - expected integer between 1 and 100",
            "invalid_request_error",
            "limit"));
        return;
    }

    std::string order = "desc";
    if (!parse_input_items_order(req->getParameter("order"), order)) {
        callback(make_error_response(
            400,
            "invalid value for 'order' - expected 'asc' or 'desc'",
            "invalid_request_error",
            "order"));
        return;
    }

    (void)req->getParameter("include");
    std::optional<ResponseStoreJson> items =
        ResponseStore::getInstance().getInputItems(response_id);
    if (!items.has_value()) {
        callback(make_error_response(
            404,
            "response not found",
            "invalid_request_error"));
        return;
    }

    ResponsesUtils::PaginateResult page =
        ResponsesUtils::paginate_input_items(
            items.value(), limit, order, req->getParameter("after"));
    if (!page.ok) {
        callback(make_error_response(
            400,
            page.error_message,
            "invalid_request_error",
            "after"));
        return;
    }

    auto resp = make_json_response(page.envelope, k200OK);
    callback(resp);
}

// ─────────────────────────────────────────────────────────────────────────────
// DELETE /v1/responses/{response_id}
// ─────────────────────────────────────────────────────────────────────────────
void ResponsesController::deleteResponse(
    const HttpRequestPtr& req,
    std::function<void(const HttpResponsePtr&)>&& callback,
    const std::string& response_id) {

    LOG_INFO("[ResponsesController] Delete response: response=" << response_id);
    const std::optional<StoredResponse> stored =
        ResponseStore::getInstance().getResponse(response_id);
    DeleteCascadeResult result =
        ResponseStore::getInstance().deleteCascade(response_id);

    if (!result.ok) {
        std::optional<std::string> param =
            result.error_code == GenAIErrorCode::REQUEST_CONFLICT
                ? std::make_optional<std::string>("response_id")
                : std::nullopt;
        callback(common::errors::makeErrorResponse(
            GenAIException(result.error_code, result.error_message, param)));
        return;
    }

    if (stored.has_value()) {
        qai_forge::ConversationReference reference;
        reference.namespace_id = "responses.http";
        reference.conversation_id = stored->session_id;
        reference.turn_id = response_id;
        qai_forge::QaiForge::getInstance().releaseConversationSubtree(reference);
    }

    json response = {
        {"id",      response_id},
        {"object",  "response"},
        {"deleted", true}
    };
    auto resp = make_json_response(response, k200OK);
    callback(resp);
}

// ─────────────────────────────────────────────────────────────────────────────
// POST /v1/responses/{response_id}/cancel
// ─────────────────────────────────────────────────────────────────────────────
void ResponsesController::cancelResponse(
    const HttpRequestPtr& req,
    std::function<void(const HttpResponsePtr&)>&& callback,
    const std::string& response_id) {

    LOG_INFO("[ResponsesController] Cancel response: response=" << response_id);
    CancelResponseResult result =
        ResponseStore::getInstance().cancelResponseDetailed(response_id);

    if (!result.ok) {
        callback(common::errors::makeErrorResponse(
            GenAIException(result.error_code, result.error_message)));
        return;
    }

    if (!result.active_job_id.empty()) {
        bool cancelled = qai_forge::QaiForge::getInstance().cancel(result.active_job_id);
        LOG_INFO("[ResponsesController] Cancel scheduler cleanup: response="
                 << response_id << " job=" << result.active_job_id
                 << " cancelled=" << (cancelled ? "true" : "false"));
    }

    auto resp = make_json_response(result.response_object, k200OK);
    callback(resp);
}
