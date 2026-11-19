// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qai_forge/adapters/LFM2Adapter.h"
#include "qai_forge/adapters/ToolCallJsonUtils.h"
#include "qai_forge/utils/Logger.h"
#include <cctype>
#include <random>
#include <sstream>
#include <stdexcept>

namespace {

std::string generateToolCallId() {
    static std::mt19937_64 rng(std::random_device{}());
    std::ostringstream oss;
    oss << "call_" << std::hex << rng();
    return oss.str();
}

// ─────────────────────────────────────────────────────────────────────────────
// LfmCallParser — recursive-descent parser for LFM2/LFM3's tool-call list:
//
//   start      := '[' call (',' call)* ']'
//   call       := IDENT '(' (pair (',' pair)*)? ')'
//   pair       := IDENT '=' value
//   value      := STRING | NUMBER | BOOLEAN | NULL_LITERAL | object | array
//   object     := standard JSON object literal
//   array      := standard JSON array literal
//   STRING     := standard double-quoted JSON string (no escape-tag wrapper,
//                 unlike Gemma's FC grammar)
// ─────────────────────────────────────────────────────────────────────────────
class LfmCallParser {
public:
    explicit LfmCallParser(const std::string& text) : text_(text), pos_(0) {}

    // Parses a single call starting at the current position (caller has
    // already consumed any leading '[' / ',').
    json parseCall() {
        skipWhitespace();
        std::string name = parseIdentifier();
        if (name.empty()) {
            throw std::runtime_error("LfmCallParser: expected function name");
        }
        skipWhitespace();
        expectChar('(');
        json arguments = json::object();
        skipWhitespace();
        if (peek() != ')') {
            while (true) {
                skipWhitespace();
                std::string key = parseIdentifier();
                if (key.empty()) {
                    throw std::runtime_error("LfmCallParser: expected argument name");
                }
                skipWhitespace();
                expectChar('=');
                skipWhitespace();
                arguments[key] = parseValue();
                skipWhitespace();
                if (peek() == ',') {
                    ++pos_;
                    continue;
                }
                break;
            }
        }
        skipWhitespace();
        expectChar(')');

        json result = json::object();
        result["name"] = name;
        result["arguments"] = std::move(arguments);
        return result;
    }

    char peek() const {
        return pos_ < text_.size() ? text_[pos_] : '\0';
    }

    void skipWhitespace() {
        while (pos_ < text_.size() &&
               std::isspace(static_cast<unsigned char>(text_[pos_]))) {
            ++pos_;
        }
    }

    void expectChar(char c) {
        if (peek() != c) {
            throw std::runtime_error(
                std::string("LfmCallParser: expected '") + c + "' at position " +
                std::to_string(pos_));
        }
        ++pos_;
    }

    std::size_t position() const { return pos_; }
    void advance(std::size_t n) { pos_ += n; }

    // After a failed parseCall() that began at `call_start`, moves to the
    // start of the next call: scans forward (string- and nesting-aware) past
    // the end of the broken call's top-level ')' and any following ','.
    // If no closing ')' exists, moves to the end of the text.
    void resyncAfterFailure(std::size_t call_start) {
        std::size_t i = call_start;
        int depth = 0;
        bool seen_paren = false;
        char quote = '\0';
        bool escaped = false;
        for (; i < text_.size(); ++i) {
            const char c = text_[i];
            if (quote != '\0') {
                if (escaped) {
                    escaped = false;
                } else if (c == '\\') {
                    escaped = true;
                } else if (c == quote) {
                    quote = '\0';
                }
                continue;
            }
            if (c == '"' || c == '\'') {
                quote = c;
            } else if (c == '(' || c == '{' || c == '[') {
                ++depth;
                if (c == '(') seen_paren = true;
            } else if (c == ')' || c == '}' || c == ']') {
                --depth;
                if (c == ')' && seen_paren && depth <= 0) {
                    ++i;
                    break;
                }
            }
        }
        pos_ = i;
        skipWhitespace();
        if (peek() == ',') ++pos_;
    }

private:
    const std::string& text_;
    std::size_t pos_;

    std::string parseIdentifier() {
        std::size_t start = pos_;
        if (pos_ >= text_.size() ||
            !(std::isalpha(static_cast<unsigned char>(text_[pos_])) ||
              text_[pos_] == '_')) {
            return "";
        }
        ++pos_;
        while (pos_ < text_.size() &&
               (std::isalnum(static_cast<unsigned char>(text_[pos_])) ||
                text_[pos_] == '_' || text_[pos_] == '.' || text_[pos_] == '-')) {
            ++pos_;
        }
        return text_.substr(start, pos_ - start);
    }

    json parseValue() {
        skipWhitespace();
        char c = peek();

        if (c == '{' || c == '[') {
            // Standard JSON object/array literal — delegate to the shared
            // balanced-brace scanner + nlohmann parser.
            std::size_t end = ToolCallJsonUtils::findBalancedJsonEnd(text_, pos_);
            if (end == std::string::npos) {
                throw std::runtime_error(
                    "LfmCallParser: unbalanced JSON literal at position " +
                    std::to_string(pos_));
            }
            // Loose parse: models emit Python-repr literals (True/None,
            // single quotes, trailing commas) inside these literals too.
            json parsed = ToolCallJsonUtils::parseLooseValue(
                text_.substr(pos_, end - pos_ + 1));
            pos_ = end + 1;
            return parsed;
        }
        if (c == '"') {
            return json(parseString());
        }
        if (text_.compare(pos_, 4, "true") == 0) {
            pos_ += 4;
            return json(true);
        }
        if (text_.compare(pos_, 5, "false") == 0) {
            pos_ += 5;
            return json(false);
        }
        if (text_.compare(pos_, 4, "null") == 0) {
            pos_ += 4;
            return json(nullptr);
        }
        // Also accept Python-style casing (True/False/None).
        if (text_.compare(pos_, 4, "True") == 0) {
            pos_ += 4;
            return json(true);
        }
        if (text_.compare(pos_, 5, "False") == 0) {
            pos_ += 5;
            return json(false);
        }
        if (text_.compare(pos_, 4, "None") == 0) {
            pos_ += 4;
            return json(nullptr);
        }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
            return parseNumber();
        }

        throw std::runtime_error(
            "LfmCallParser: unrecognized value at position " + std::to_string(pos_));
    }

    std::string parseString() {
        expectChar('"');
        std::string result;
        while (pos_ < text_.size() && text_[pos_] != '"') {
            if (text_[pos_] == '\\' && pos_ + 1 < text_.size()) {
                ++pos_;
                char escaped = text_[pos_];
                switch (escaped) {
                    case 'n': result.push_back('\n'); break;
                    case 't': result.push_back('\t'); break;
                    case 'r': result.push_back('\r'); break;
                    case '"': result.push_back('"'); break;
                    case '\\': result.push_back('\\'); break;
                    default: result.push_back(escaped); break;
                }
                ++pos_;
            } else {
                result.push_back(text_[pos_]);
                ++pos_;
            }
        }
        expectChar('"');
        return result;
    }

    json parseNumber() {
        std::size_t start = pos_;
        if (peek() == '-') ++pos_;
        bool has_digits = false;
        while (pos_ < text_.size() && std::isdigit(static_cast<unsigned char>(text_[pos_]))) {
            ++pos_;
            has_digits = true;
        }
        bool is_float = false;
        if (peek() == '.') {
            is_float = true;
            ++pos_;
            while (pos_ < text_.size() && std::isdigit(static_cast<unsigned char>(text_[pos_]))) {
                ++pos_;
                has_digits = true;
            }
        }
        if (peek() == 'e' || peek() == 'E') {
            is_float = true;
            ++pos_;
            if (peek() == '+' || peek() == '-') ++pos_;
            while (pos_ < text_.size() && std::isdigit(static_cast<unsigned char>(text_[pos_]))) {
                ++pos_;
            }
        }
        if (!has_digits) {
            throw std::runtime_error(
                "LfmCallParser: malformed number at position " + std::to_string(start));
        }
        std::string literal = text_.substr(start, pos_ - start);
        if (!is_float) {
            try {
                return json(static_cast<int64_t>(std::stoll(literal)));
            } catch (const std::exception&) {
            }
        }
        return json(std::stod(literal));
    }
};

json toOpenAiToolCall(const json& lfm_call) {
    json tool_call = json::object();
    tool_call["id"] = generateToolCallId();
    tool_call["type"] = "function";
    json function = json::object();
    function["name"] = lfm_call.value("name", "");
    function["arguments"] = lfm_call.value("arguments", json::object()).dump();
    tool_call["function"] = std::move(function);
    return tool_call;
}

} // namespace

json LFM2Adapter::parseToolCalls(const std::string& response_text,
                                  const json& tools) const {
    json tool_calls = json::array();

    static const std::string kOpenTag = "<|tool_call_start|>";
    static const std::string kCloseTag = "<|tool_call_end|>";

    std::size_t pos = 0;
    while (true) {
        std::size_t open_pos = response_text.find(kOpenTag, pos);
        if (open_pos == std::string::npos) {
            break;
        }
        std::size_t content_start = open_pos + kOpenTag.size();
        std::size_t close_pos = response_text.find(kCloseTag, content_start);
        const bool has_close_tag = close_pos != std::string::npos;
        if (!has_close_tag) {
            // Output was likely cut by max_tokens or the model skipped the
            // end tag. Parse to end of text; calls that are incomplete fail
            // locally below and are dropped.
            LOG_WARN("[LFM2Adapter] Found opening tag without matching "
                     "closing tag — parsing to end of text");
            close_pos = response_text.size();
        }

        std::string payload = response_text.substr(
            content_start, close_pos - content_start);

        // Trim whitespace and the surrounding '[' ']' list brackets, then
        // parse each comma-separated call individually — more robust than
        // a single parse of the whole bracketed list when the model emits
        // trailing commas or minor spacing irregularities between calls.
        std::size_t trim_start = payload.find_first_not_of(" \t\r\n");
        std::size_t trim_end = payload.find_last_not_of(" \t\r\n");
        if (trim_start == std::string::npos) {
            if (!has_close_tag) break;
            pos = close_pos + kCloseTag.size();
            continue;
        }
        std::string trimmed = payload.substr(trim_start, trim_end - trim_start + 1);
        if (!trimmed.empty() && trimmed.front() == '[') {
            // Drop the list brackets; the closing one may be missing when
            // the output was truncated.
            trimmed.erase(0, 1);
            if (!trimmed.empty() && trimmed.back() == ']') {
                trimmed.pop_back();
            }
        }

        // Each call is parsed on its own: a malformed call is skipped and
        // the parser resyncs to the next one instead of dropping the list.
        LfmCallParser parser(trimmed);
        while (true) {
            parser.skipWhitespace();
            if (parser.position() >= trimmed.size()) {
                break;
            }
            const std::size_t call_start = parser.position();
            try {
                json call = parser.parseCall();
                tool_calls.push_back(toOpenAiToolCall(call));
            } catch (const std::exception& e) {
                LOG_WARN("[LFM2Adapter] Failed to parse tool call: " << e.what());
                parser.resyncAfterFailure(call_start);
                continue;
            }
            parser.skipWhitespace();
            if (parser.peek() == ',') {
                parser.advance(1);
                continue;
            }
            break;
        }

        if (!has_close_tag) break;
        pos = close_pos + kCloseTag.size();
    }

    // Case-insensitive tool-name remap / rejection against the caller's
    // declared tools. Calls for names that don't match any declared tool
    // are dropped rather than silently passed through with an
    // unrecognized name.
    if (!tool_calls.empty() && tools.is_array() && !tools.empty()) {
        json filtered = json::array();
        for (auto& call : tool_calls) {
            std::string called_name =
                call.value("function", json::object()).value("name", "");
            auto normalized =
                ToolCallJsonUtils::normalizeToolName(called_name, tools);
            if (!normalized.has_value()) {
                LOG_WARN("[LFM2Adapter] Dropping tool call for "
                         "unrecognized tool name: " << called_name);
                continue;
            }
            if (normalized.value() != called_name) {
                call["function"]["name"] = normalized.value();
            }
            filtered.push_back(std::move(call));
        }
        tool_calls = std::move(filtered);
    }

    return tool_calls;
}
