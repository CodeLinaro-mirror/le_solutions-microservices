// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "DecisionPrompt.h"

#include "common/common.h"
#include "common/chat.h" // also pulls in common/jinja/{runtime,parser,caps}.h, relative to common/

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <functional>
#include <set>
#include <unordered_set>

namespace qai_forge::llamacpp_decision {

// Shared special-token escaping for model-specific render paths.
json decisionEscapeJson(const json& val, const std::function<std::string(const std::string&)>& escape_fn,
                         int depth = 0);

namespace {

std::string decisionMetaStr(const llama_model* model, const std::string& key) {
    char buf[256];
    const int32_t n = llama_model_meta_val_str(model, key.c_str(), buf, sizeof(buf));
    return n < 0 ? std::string() : std::string(buf);
}

// Collect control-token spellings so rendered user text can escape them.
void initQuotedSpellings(const llama_vocab* vocab, uint32_t attrs, std::size_t min_size,
                          std::vector<std::string>& quoted_spellings, std::string& quoted_first) {
    for (llama_token id = 0; id < llama_vocab_n_tokens(vocab); id++) {
        if (llama_vocab_get_attr(vocab, id) & attrs) {
            const std::string text = llama_vocab_get_text(vocab, id);
            if (text.size() >= min_size) {
                quoted_spellings.push_back(text);
            }
        }
    }
    std::stable_sort(quoted_spellings.begin(), quoted_spellings.end(),
                      [](const std::string& a, const std::string& b) { return a.size() > b.size(); });
    for (const auto& spelling : quoted_spellings) {
        if (quoted_first.find(spelling[0]) == std::string::npos) {
            quoted_first += spelling[0];
        }
    }
}

// KEV rendering preserves object keys as labels.
std::string decisionKevRender(const json& val, int indent, int depth) {
    if (depth >= 128) {
        throw std::invalid_argument("JSON is nested more than 128 levels deep");
    }
    const std::string pad(2 * static_cast<std::size_t>(indent), ' ');
    if (val.is_null()) {
        return "";
    }
    if (val.is_string()) {
        return val.get<std::string>();
    }
    if (val.is_boolean()) {
        return val.get<bool>() ? "True" : "False";
    }
    if (val.is_array()) {
        std::string out;
        for (const auto& item : val) {
            const std::string text = decisionKevRender(item, indent + 1, depth + 1);
            const std::size_t first = text.find_first_not_of(" \t\n\r");
            out += (out.empty() ? "" : "\n") + pad + "- " + text.substr(std::min(text.size(), first));
        }
        return out;
    }
    if (val.is_object()) {
        std::string out;
        for (const auto& [key, item] : val.items()) {
            const bool is_nested = item.is_object() || item.is_array();
            out += (out.empty() ? "" : "\n") + pad + key + (is_nested ? ":\n" : ": ") +
                   decisionKevRender(item, is_nested ? indent + 1 : 0, depth + 1);
        }
        return out;
    }
    return val.dump();
}

std::string decisionKevText(const json& val) {
    return decisionEscapeSpecialTokens(decisionKevRender(val, 0, 0));
}

// Used to escape text throughout nested state values.
json decisionReplaceText(const json& val, const std::string& search, const std::string& replace, int depth = 0) {
    if (depth >= 128) {
        throw std::invalid_argument("JSON is nested more than 128 levels deep");
    }
    if (val.is_string()) {
        std::string str = val.get<std::string>();
        std::size_t pos = 0;
        while ((pos = str.find(search, pos)) != std::string::npos) {
            str.replace(pos, search.size(), replace);
            pos += replace.size();
        }
        return str;
    }
    if (val.is_array()) {
        json out = json::array();
        for (const auto& item : val) {
            out.push_back(decisionReplaceText(item, search, replace, depth + 1));
        }
        return out;
    }
    if (val.is_object()) {
        json out = json::object();
        for (const auto& [key, item] : val.items()) {
            out[key] = decisionReplaceText(item, search, replace, depth + 1);
        }
        return out;
    }
    return val;
}

// LEV templates require sorted object keys.
json decisionSortKeys(const json& val, int depth = 0) {
    if (depth >= 128) {
        throw std::invalid_argument("JSON is nested more than 128 levels deep");
    }
    if (val.is_array()) {
        json out = json::array();
        for (const auto& item : val) {
            out.push_back(decisionSortKeys(item, depth + 1));
        }
        return out;
    }
    if (val.is_object()) {
        std::map<std::string, json> sorted;
        for (const auto& [key, item] : val.items()) {
            sorted[key] = decisionSortKeys(item, depth + 1);
        }
        json out = json::object();
        for (const auto& [key, item] : sorted) {
            out[key] = item;
        }
        return out;
    }
    return val;
}

const char* decisionQuestionTypeNameJson(DecisionQuestionKind type) {
    return decisionQuestionKindName(type);
}

} // namespace

std::string decisionEscapeSpecialTokens(const std::string& text) {
    const auto is_name = [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
    };
    std::string out;
    std::size_t n_done = 0;
    for (std::size_t i = text.find("<|"); i != std::string::npos; i = text.find("<|", std::max(i + 1, n_done))) {
        std::size_t j = i + 2;
        while (j < text.size() && is_name(text[j])) {
            j++;
        }
        if (j > i + 2 && text.compare(j, 2, "|>") == 0) {
            out.append(text, n_done, i - n_done);
            out += "<\xC2\xA6";
            out.append(text, i + 2, j - i - 2);
            out += "\xC2\xA6>";
            n_done = j + 2;
        }
    }
    if (n_done == 0) {
        return text;
    }
    out.append(text, n_done, std::string::npos);
    return out;
}

bool DecisionTypeInfo::canUseImages() const {
    switch (type) {
        case COMMON_DECISION_TYPE_OPENJEV:
        case COMMON_DECISION_TYPE_PPLX_DECIDER:
        case COMMON_DECISION_TYPE_VLLM_D3:
        case COMMON_DECISION_TYPE_LFM2_D1:
        case COMMON_DECISION_TYPE_LFM2_D1_OMNI:
        case COMMON_DECISION_TYPE_LFM3_D1:
        case COMMON_DECISION_TYPE_LFM3_D1_OMNI:
            return true;
        default:
            return false;
    }
}

bool DecisionTypeInfo::nullStateAllowed() const {
    switch (type) {
        case COMMON_DECISION_TYPE_LFM2_D1:
        case COMMON_DECISION_TYPE_LFM2_D1_OMNI:
        case COMMON_DECISION_TYPE_VLLM_D3:
        case COMMON_DECISION_TYPE_LFM3_D1:
        case COMMON_DECISION_TYPE_LFM3_D1_OMNI:
            return true;
        default:
            return false;
    }
}

DecisionModelType DecisionTypeInfo::scoringType() const {
    switch (type) {
        case COMMON_DECISION_TYPE_LEV:          return DecisionModelType::Lev;
        case COMMON_DECISION_TYPE_VLLM_D3:      return DecisionModelType::VllmD3;
        case COMMON_DECISION_TYPE_LFM2_D1_OMNI: return DecisionModelType::Lfm2D1Omni;
        case COMMON_DECISION_TYPE_LFM3_D1:
        case COMMON_DECISION_TYPE_LFM3_D1_OMNI: return DecisionModelType::Lfm3D1;
        default:                                return DecisionModelType::Other;
    }
}

bool decisionIsSpoken(const json& instructions) {
    return instructions.is_object() && instructions.value("type", std::string()) == "input_audio";
}

DecisionTypeInfo initDecisionType(const llama_model* model, const llama_vocab* vocab) {
    const common_decision_type model_type = common_get_decision_type(model);
    if (model_type == COMMON_DECISION_TYPE_NONE) {
        throw DecisionNotImplemented("This model is not a decision model");
    }

    static const std::set<common_decision_type> kSupported = {
        COMMON_DECISION_TYPE_OPENJEV,       COMMON_DECISION_TYPE_LEV,     COMMON_DECISION_TYPE_KEV,
        COMMON_DECISION_TYPE_LAYA,          COMMON_DECISION_TYPE_PPLX_DECIDER,
        COMMON_DECISION_TYPE_VLLM_D3,       COMMON_DECISION_TYPE_LFM2_D1, COMMON_DECISION_TYPE_LFM2_D1_OMNI,
        COMMON_DECISION_TYPE_GRANITE_SWITCH,
        COMMON_DECISION_TYPE_LFM3_D1,       COMMON_DECISION_TYPE_LFM3_D1_OMNI,
    };

    const std::string prefix    = decisionMetaStr(model, "general.architecture") + ".decision.";
    const std::string type_name = decisionMetaStr(model, prefix + "type");

    if (kSupported.find(model_type) == kSupported.end()) {
        throw DecisionNotImplemented("decision model type not implemented: " + type_name);
    }

    DecisionTypeInfo info;

    const char* tmpl_src = llama_model_chat_template(model, "systemone");
    if (tmpl_src == nullptr) {
        throw std::runtime_error("decision model has no \"systemone\" template");
    }
    info.tmpl = std::make_shared<const common_chat_template>(tmpl_src, "", "");

    const std::string prefix_temp = prefix + "temperature.";
    for (int32_t i = 0; i < llama_model_meta_count(model); i++) {
        char key[256];
        char val[64];
        if (llama_model_meta_key_by_index(model, i, key, sizeof(key)) < 0 ||
            !string_starts_with(key, prefix_temp)) {
            continue;
        }
        if (llama_model_meta_val_str_by_index(model, i, val, sizeof(val)) < 0) {
            continue;
        }
        const float temp = std::strtof(val, nullptr);
        if (temp <= 0.0f) {
            throw std::runtime_error(string_format("invalid decision temperature: %s = %s", key, val));
        }
        info.temperatures[key + prefix_temp.size()] = temp;
    }

    const std::string prefix_bias = prefix + "score_bias.";
    for (int32_t i = 0; i < llama_model_meta_count(model); i++) {
        char key[256];
        char val[64];
        if (llama_model_meta_key_by_index(model, i, key, sizeof(key)) < 0 ||
            !string_starts_with(key, prefix_bias)) {
            continue;
        }
        if (llama_model_meta_val_str_by_index(model, i, val, sizeof(val)) < 0) {
            continue;
        }
        const auto parts  = string_split<std::string>(key + prefix_bias.size(), '.');
        const std::size_t n     = parts.size() == 2 ? std::strtoul(parts[0].c_str(), nullptr, 10) : 0;
        const std::size_t level = parts.size() == 2 ? std::strtoul(parts[1].c_str(), nullptr, 10) : 0;
        if (n < 2 || n > 255 || level >= n) {
            throw std::runtime_error(string_format("invalid decision score bias: %s", key));
        }
        auto& bias = info.score_bias[n];
        bias.resize(n, 0.0f);
        bias[level] = std::strtof(val, nullptr);
    }

    if (model_type == COMMON_DECISION_TYPE_OPENJEV) {
        const std::string letters = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
        for (const char c : letters) {
            const auto toks = common_tokenize(vocab, std::string(1, c), false, false);
            if (toks.size() != 1) {
                throw std::runtime_error(string_format("decision label '%c' is not a single token", c));
            }
            info.labels.push_back(toks[0]);
        }
        info.n_options_max   = info.labels.size();
        info.noul_true_first = true;
    } else if (model_type == COMMON_DECISION_TYPE_LEV || model_type == COMMON_DECISION_TYPE_GRANITE_SWITCH ||
               model_type == COMMON_DECISION_TYPE_PPLX_DECIDER || model_type == COMMON_DECISION_TYPE_VLLM_D3) {
        std::vector<std::string> codes;
        for (char a = 'A'; a <= 'Z'; a++) {
            codes.push_back(std::string(1, a));
        }
        for (char a = 'A'; a <= 'Z'; a++) {
            for (char b = 'A'; b <= 'Z'; b++) {
                codes.push_back(std::string{a, b});
            }
        }
        for (const auto& code : codes) {
            const auto toks = common_tokenize(vocab, code, false, false);
            if (toks.size() == 1 && info.labels.size() < 255) {
                info.labels.push_back(toks[0]);
                info.label_texts.push_back(code);
            }
        }
        info.n_options_max = info.labels.size();
        if (model_type == COMMON_DECISION_TYPE_VLLM_D3) {
            info.canonical_legend = true;
        }
        if (model_type == COMMON_DECISION_TYPE_GRANITE_SWITCH) {
            info.noul_true_first = true;
        }
    } else if (model_type == COMMON_DECISION_TYPE_KEV) {
        const auto toks = common_tokenize(vocab, "<|box_end|>", false, true);
        if (toks.size() != 1) {
            throw std::runtime_error("decision model has no <|box_end|> token");
        }
        info.token_marker  = toks[0];
        info.n_options_max = 255;
    } else if (model_type == COMMON_DECISION_TYPE_LAYA) {
        info.token_marker = llama_vocab_mask(vocab);
        info.token_sep    = llama_vocab_sep(vocab);
        if (info.token_marker == LLAMA_TOKEN_NULL || info.token_sep == LLAMA_TOKEN_NULL) {
            throw std::runtime_error("decision model has no mask or sep token");
        }
        info.text_marker = common_token_to_piece(vocab, info.token_marker, true);

        const std::string val = decisionMetaStr(model, prefix + "max_head_tokens");
        info.max_head_tokens  = std::strtoul(val.c_str(), nullptr, 10);
        if (info.max_head_tokens == 0) {
            throw std::runtime_error("decision model has no valid max_head_tokens");
        }
        info.n_options_max = 255;
    } else if (model_type == COMMON_DECISION_TYPE_LFM2_D1) {
        info.n_options_max   = 255;
        info.noul_true_first = true;
    } else if (model_type == COMMON_DECISION_TYPE_LFM2_D1_OMNI) {
        info.token_marker = llama_vocab_mask(vocab);
        if (info.token_marker == LLAMA_TOKEN_NULL) {
            throw std::runtime_error("decision model has no mask token");
        }
        info.n_options_max = 255;
    } else if (model_type == COMMON_DECISION_TYPE_LFM3_D1 || model_type == COMMON_DECISION_TYPE_LFM3_D1_OMNI) {
        info.n_options_max   = 255;
        info.noul_true_first = true;
        initQuotedSpellings(vocab, LLAMA_TOKEN_ATTR_CONTROL, 2, info.quoted_spellings, info.quoted_first);
    }

    info.type = model_type;
    return info;
}

std::vector<DecisionQuestionSpec> parseDecisionQuestions(const DecisionTypeInfo& info, const json& body) {
    if (!body.contains("state") || (body.at("state").is_null() && !info.nullStateAllowed())) {
        throw std::invalid_argument("\"state\" must be provided");
    }
    if (!body.contains("questions") || !body.at("questions").is_object() || body.at("questions").empty()) {
        throw std::invalid_argument("\"questions\" must be a non-empty object");
    }

    std::vector<DecisionQuestionSpec> questions;
    for (const auto& [id, q] : body.at("questions").items()) {
        auto err = [&id](const std::string& msg) { return std::invalid_argument("questions." + id + ": " + msg); };
        if (!q.is_object()) {
            throw err("must be an object");
        }

        const json instructions = q.contains("instructions") ? q.at("instructions") : json();
        if (instructions.is_null() && info.type != COMMON_DECISION_TYPE_VLLM_D3) {
            throw err("\"instructions\" must be provided");
        }
        if (info.type == COMMON_DECISION_TYPE_LFM3_D1 && decisionIsSpoken(instructions)) {
            throw err("spoken instructions need a model with audio input");
        }

        DecisionQuestionSpec question;
        question.name         = id;
        question.instructions = instructions;

        const std::string type_name = q.value("type", std::string());
        const json criteria         = q.contains("criteria") ? q.at("criteria") : json();

        if (type_name == "choice") {
            question.type = DecisionQuestionKind::Choice;
            if (!criteria.is_object() || criteria.empty()) {
                throw err("\"criteria\" must be a non-empty object");
            }
            for (const auto& [key, description] : criteria.items()) {
                question.options.push_back({key, description});
            }
        } else if (type_name == "score") {
            question.type = DecisionQuestionKind::Score;
            if (!criteria.is_array() || criteria.size() < 2 || criteria.size() > 10) {
                throw err("\"criteria\" must be an array of 2 to 10 levels");
            }
            for (std::size_t i = 0; i < criteria.size(); i++) {
                question.options.push_back({std::to_string(i), criteria.at(i)});
            }
        } else if (type_name == "noul") {
            question.type = DecisionQuestionKind::Noul;
            if (!criteria.is_null() && !criteria.is_object()) {
                throw err("\"criteria\" must be an object");
            }
            for (const char* key : {"false", "true"}) {
                json description;
                if (criteria.is_object() && criteria.contains(key)) {
                    description = criteria.at(key);
                } else if (criteria.is_object() && info.type == COMMON_DECISION_TYPE_LFM2_D1_OMNI) {
                    // lfm2-d1-omni also reads the descriptions under "no" and "yes"
                    const char* alias = std::string(key) == "true" ? "yes" : "no";
                    description        = criteria.contains(alias) ? criteria.at(alias) : json();
                }
                question.options.push_back({key, description});
            }
            if (info.noul_true_first) {
                std::swap(question.options[0], question.options[1]);
            }
        } else {
            throw err("\"type\" must be one of: choice, score, noul");
        }

        if (question.options.size() > info.n_options_max) {
            throw err(string_format(
                "too many options (%zu), this model supports at most %zu", question.options.size(), info.n_options_max));
        }

        questions.push_back(std::move(question));
    }
    return questions;
}

json parseDecisionState(const DecisionTypeInfo& info, const json& body) {
    (void) info; // every in-scope type reads the caller's "state" verbatim -- parse_state() is a no-op for all of them
    return body.value("state", json());
}

void validateDecisionMedia(const DecisionTypeInfo& info,
                           const json& decision,
                           const std::vector<DecisionMediaRef>& media_refs) {
    const json indices = decision.value("media_indices", json::array());
    if (!indices.is_array()) {
        throw std::invalid_argument("media_indices must be an array");
    }
    if (indices.size() > kDecisionMaxImages) {
        throw std::invalid_argument(string_format(
            "too many images, the maximum is %zu", kDecisionMaxImages));
    }

    std::unordered_set<std::size_t> used;
    auto check_index = [&](const json& value, const std::string& expected_kind) {
        if (!value.is_number_unsigned()) {
            throw std::invalid_argument("decision media reference must be an unsigned index");
        }
        const std::size_t index = value.get<std::size_t>();
        if (index >= media_refs.size() || media_refs[index].index != index ||
            media_refs[index].kind != expected_kind || !media_refs[index].data ||
            media_refs[index].len == 0 || !used.insert(index).second) {
            throw std::invalid_argument("invalid or duplicate decision media reference");
        }
        if (!info.canUseImages()) {
            throw std::invalid_argument("this decision model does not accept media");
        }
    };

    for (const auto& index : indices) {
        if (!index.is_number_unsigned() || index.get<std::size_t>() >= media_refs.size()) {
            throw std::invalid_argument("invalid decision media index");
        }
        const std::size_t media_index = index.get<std::size_t>();
        const std::string& kind = media_refs[media_index].kind;
        if (kind != "image" && kind != "audio") {
            throw std::invalid_argument("invalid decision media kind");
        }
        check_index(index, kind);
    }

    if (decision.contains("questions") && decision["questions"].is_object()) {
        for (const auto& [_, question] : decision["questions"].items()) {
            if (!question.is_object() || !question.contains("instructions") ||
                !question["instructions"].is_object() ||
                question["instructions"].value("type", "") != "input_audio") {
                continue;
            }
            const json audio = question["instructions"].value(
                "input_audio", json::object());
            if (!audio.is_object() || !audio.contains("media_index")) {
                throw std::invalid_argument("spoken audio is missing its media reference");
            }
            check_index(audio["media_index"], "audio");
        }
    }

    if (used.size() != media_refs.size()) {
        throw std::invalid_argument("media_refs contains an unreferenced item");
    }
}

std::size_t decisionNVariants(const DecisionTypeInfo& info, const DecisionQuestionSpec& question) {
    return qai_forge::llamacpp_decision::decisionNVariants(info.scoringType(), question.type, question.options.size());
}

namespace {

// Builds token labels shared by LFM2_D1 and LFM3_D1.
void decisionD1Labels(const DecisionTypeInfo& info, const llama_vocab* vocab, const DecisionQuestionSpec& question,
                       std::vector<std::string>& texts, std::vector<std::vector<llama_token>>& groups) {
    const std::size_t n_options = question.options.size();

    auto get_single_tokens = [&](const std::vector<std::string>& forms) {
        std::vector<llama_token> out;
        for (const auto& form : forms) {
            const auto toks = common_tokenize(vocab, form, false, false);
            if (toks.size() == 1 && std::find(out.begin(), out.end(), toks[0]) == out.end()) {
                out.push_back(toks[0]);
            }
        }
        return out;
    };

    if (question.type != DecisionQuestionKind::Choice) {
        for (const auto& opt : question.options) {
            std::vector<llama_token> group;
            if (question.type == DecisionQuestionKind::Score) {
                group = get_single_tokens({opt.key});
            } else if (opt.key == "true") {
                group = get_single_tokens({"yes", "Yes", "YES"});
            } else {
                group = get_single_tokens({"no", "No", "NO"});
            }
            if (group.empty()) {
                throw std::runtime_error("decision label is not a single token: " + opt.key);
            }
            texts.push_back(opt.key);
            groups.push_back(group);
        }
        return;
    }

    bool is_letters = true;
    for (const auto& opt : question.options) {
        is_letters = is_letters && opt.key.size() == 1 && std::isalpha(static_cast<unsigned char>(opt.key[0]));
    }

    std::vector<std::string> codes;
    for (std::size_t i = 0; i < n_options; i++) {
        if (is_letters) {
            codes.push_back(question.options[i].key);
        } else if (n_options <= 26) {
            codes.push_back(std::string(1, static_cast<char>('A' + i)));
        } else if (info.isLfm3D1()) {
            // LFM3-D1 uses A..Z then AA, AB, AC...; LFM2-D1 uses numeric labels.
            codes.push_back(i < 26 ? std::string(1, static_cast<char>('A' + i))
                                    : std::string{static_cast<char>('A' + (i - 26) / 26),
                                                  static_cast<char>('A' + (i - 26) % 26)});
        } else {
            codes.push_back(string_format("%02zu", i));
        }
    }

    std::vector<std::string> pool;
    for (char c = 'A'; c <= 'Z'; c++) {
        pool.push_back(std::string(1, c));
    }
    for (int i = 0; i < 100; i++) {
        pool.push_back(string_format("%02d", i));
    }
    for (char c = 'a'; c <= 'z'; c++) {
        pool.push_back(std::string(1, c));
    }
    for (int i = 0; i < 200; i++) {
        pool.push_back(string_format("#%d", i));
    }
    for (char a = 'A'; a <= 'Z'; a++) {
        for (char b = 'A'; b <= 'Z'; b++) {
            pool.push_back(std::string{a, b});
        }
    }

    std::vector<llama_token> used;
    auto take = [&](const std::string& code) {
        const auto toks = common_tokenize(vocab, code, false, false);
        if (toks.size() != 1 || std::find(used.begin(), used.end(), toks[0]) != used.end()) {
            return false;
        }
        used.push_back(toks[0]);
        std::vector<llama_token> group = {toks[0]};
        for (const llama_token tok : get_single_tokens({" " + code})) {
            if (tok != toks[0]) {
                group.push_back(tok);
            }
        }
        texts.push_back(code);
        groups.push_back(group);
        return true;
    };
    for (const auto& code : codes) {
        bool is_taken = take(code);
        for (std::size_t i = 0; !is_taken && i < pool.size(); i++) {
            is_taken = take(pool[i]);
        }
        if (!is_taken) {
            throw std::invalid_argument(string_format("no single-token label left for %zu options", n_options));
        }
    }
}

// Builds the template options object.
json decisionRenderOptions(const DecisionTypeInfo& info, const llama_vocab* vocab, const DecisionQuestionSpec& question,
                            std::size_t variant) {
    const std::size_t n_options = question.options.size();

    std::vector<std::string> d1_texts;
    std::vector<std::vector<llama_token>> d1_groups;
    if (info.type == COMMON_DECISION_TYPE_LFM2_D1 || info.isLfm3D1()) {
        decisionD1Labels(info, vocab, question, d1_texts, d1_groups);
    }

    json options = json::array();
    for (std::size_t i = 0; i < n_options; i++) {
        const auto& opt = question.options[variant == 0 ? i : n_options - 1 - i];
        json option     = json{{"key", opt.key}, {"description", opt.description}};
        if (info.type == COMMON_DECISION_TYPE_KEV) {
            option["key"] = decisionKevText(opt.key);
            if (!opt.description.is_null()) {
                option["description"] = decisionKevText(opt.description);
            }
        }
        if (!info.label_texts.empty()) {
            option["label"] = info.label_texts[i];
        }
        if (!d1_texts.empty()) {
            option["label"] = d1_texts[i];
        }
        options.push_back(option);
    }
    return options;
}

// Inserts a zero-width space (U+200B) after the first UTF-8 character of each
// occurrence of a quoted spelling, repeating until a pass makes no further
// changes (a break can expose a new, previously-overlapped match).
// LFM3_D1/LFM3_D1_OMNI only.
std::string d1Break(const DecisionTypeInfo& info, const std::string& text) {
    static const std::string kZwsp = "\xE2\x80\x8B";
    std::string cur = text;
    for (bool changed = true; changed;) {
        changed = false;
        std::string out;
        for (std::size_t i = 0; i < cur.size();) {
            const std::string* hit = nullptr;
            if (info.quoted_first.find(cur[i]) != std::string::npos) {
                for (const auto& spelling : info.quoted_spellings) {
                    if (cur.compare(i, spelling.size(), spelling) == 0) {
                        hit = &spelling;
                        break;
                    }
                }
            }
            if (hit == nullptr) {
                out += cur[i++];
                continue;
            }
            const unsigned char c = static_cast<unsigned char>((*hit)[0]);
            const std::size_t n   = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
            out += hit->substr(0, n) + kZwsp + hit->substr(n);
            i += hit->size();
            changed = true;
        }
        cur = std::move(out);
    }
    return cur;
}

// Renders the systemone template for supported types.
std::string decisionRender(const DecisionTypeInfo& info, const llama_vocab* vocab, const json& state,
                            const std::vector<DecisionQuestionSpec>& /*questions*/, const DecisionQuestionSpec& question,
                            std::size_t variant, std::size_t n_images, bool is_audio, const std::string& media_marker) {
    json inp = json{
        {"id", question.name},
        {"type", decisionQuestionTypeNameJson(question.type)},
        {"instructions", question.instructions},
        {"state", state},
        {"options", decisionRenderOptions(info, vocab, question, variant)},
    };

    if (info.type == COMMON_DECISION_TYPE_LEV) {
        inp = decisionSortKeys(inp);
    }

    if (info.type == COMMON_DECISION_TYPE_KEV) {
        inp["state"]        = decisionKevText(state);
        inp["instructions"] = decisionKevText(question.instructions);
    }

    if (!info.text_marker.empty()) {
        inp = decisionReplaceText(inp, info.text_marker, " ");
    }

    // For LFM3-D1-Omni, a spoken question is heard where its text would be,
    // after the media of the state.
    const bool is_spoken = decisionIsSpoken(question.instructions);
    if (is_spoken) {
        inp["instructions"] = "";
    }
    if (info.isLfm3D1()) {
        inp = decisionEscapeJson(inp, [&info](const std::string& text) { return d1Break(info, text); });
    }

    if (info.type == COMMON_DECISION_TYPE_LFM2_D1_OMNI) {
        static const std::string kD1OmniMarker       = "<<d1omni:";
        static const std::string kD1OmniSep          = "<<d1omni:sep>>";
        static const std::string kD1OmniMarkState     = "<<d1omni:state>>";
        static const std::string kD1OmniMarkQuestion  = "<<d1omni:question>>";
        static const std::string kD1OmniMarkOption    = "<<d1omni:option>>";

        inp = decisionEscapeJson(inp, decisionEscapeSpecialTokens);
        inp = decisionReplaceText(inp, kD1OmniMarker, "<<d1omni ");
        inp["audio"]         = is_audio;
        inp["sep"]           = kD1OmniSep;
        inp["mark_state"]    = kD1OmniMarkState;
        inp["mark_question"] = kD1OmniMarkQuestion;
        inp["mark_option"]   = kD1OmniMarkOption;
    }

    json images = json::array();
    if (n_images > 0 || is_spoken) {
        inp = decisionReplaceText(inp, media_marker, " ");
        for (std::size_t i = 0; i < n_images; i++) {
            images.push_back(media_marker);
        }
    }
    inp["images"] = images;
    if (is_spoken) {
        inp["instructions"] = media_marker;
    }

    jinja::context ctx(info.tmpl->source());
    // Convert to common_json because llama.cpp only defines global_from_json for that type.
    jinja::global_from_json(ctx, common_json::parse(inp.dump()), false);
    jinja::runtime runtime(ctx);
    const jinja::value results = runtime.execute(info.tmpl->prog);
    return jinja::runtime::gather_string_parts(results)->as_string().str();
}

} // namespace

// Applies the supplied escape function recursively to JSON strings.
json decisionEscapeJson(const json& val, const std::function<std::string(const std::string&)>& escape_fn,
                         int depth) {
    if (depth >= 128) {
        throw std::invalid_argument("JSON is nested more than 128 levels deep");
    }
    if (val.is_string()) {
        return escape_fn(val.get<std::string>());
    }
    if (val.is_array()) {
        json out = json::array();
        for (const auto& item : val) {
            out.push_back(decisionEscapeJson(item, escape_fn, depth + 1));
        }
        return out;
    }
    if (val.is_object()) {
        json out = json::object();
        for (const auto& [key, item] : val.items()) {
            out[escape_fn(key)] = decisionEscapeJson(item, escape_fn, depth + 1);
        }
        return out;
    }
    return val;
}

namespace {

// Builds the LAYA marker read plan.
DecisionTokenPlan buildLayaTokenPlan(const DecisionTypeInfo& info, std::vector<llama_token> tokens,
                                      const DecisionQuestionSpec& question) {
    const std::size_t n_options = question.options.size();
    const auto invalid          = std::runtime_error("unexpected layout of the decision prompt");

    std::vector<std::size_t> markers;
    for (std::size_t i = 0; i < tokens.size(); i++) {
        if (tokens[i] == info.token_marker) {
            markers.push_back(i);
        }
    }
    if (markers.size() != n_options || markers[0] < 2 || tokens[markers[0] - 1] != info.token_sep ||
        tokens.back() != info.token_sep) {
        throw invalid;
    }
    const std::size_t head_end = markers[0] - 1;
    const std::size_t opts_end =
        static_cast<std::size_t>(std::find(tokens.begin() + static_cast<long>(markers.back()), tokens.end(),
                                            info.token_sep) -
                                  tokens.begin());
    if (opts_end + 1 >= tokens.size()) {
        throw invalid;
    }

    std::vector<std::vector<llama_token>> options;
    std::size_t n_options_tokens = 0;
    auto set_max                = [&](std::size_t n_max) {
        n_options_tokens = 0;
        for (auto& opt : options) {
            opt.resize(std::min(opt.size(), n_max));
            n_options_tokens += opt.size();
        }
    };
    for (std::size_t i = 0; i < n_options; i++) {
        const std::size_t end = i + 1 < n_options ? markers[i + 1] : opts_end;
        options.emplace_back(tokens.begin() + static_cast<long>(markers[i]), tokens.begin() + static_cast<long>(end));
    }
    set_max(info.max_option_tokens + 1);
    if (n_options_tokens + 16 > info.max_head_tokens) {
        set_max(std::max<std::size_t>(4, (info.max_head_tokens - std::min(info.max_head_tokens, std::size_t{16})) /
                                              n_options));
    }
    const std::size_t n_question_max =
        std::max<std::size_t>(8, info.max_head_tokens - std::min(info.max_head_tokens, n_options_tokens));

    DecisionTokenPlan out;
    out.tokens.push_back(tokens[0]);
    out.tokens.insert(out.tokens.end(), tokens.begin() + 1,
                       tokens.begin() + static_cast<long>(std::min(head_end, 1 + n_question_max)));
    out.tokens.push_back(info.token_sep);
    for (const auto& opt : options) {
        out.plan.markers.push_back(out.tokens.size());
        out.tokens.insert(out.tokens.end(), opt.begin(), opt.end());
    }
    out.tokens.insert(out.tokens.end(), tokens.begin() + static_cast<long>(opts_end), tokens.end());

    out.plan.column = static_cast<int>(question.type);
    return out;
}

// Builds the KEV dot-product read plan.
DecisionTokenPlan buildKevTokenPlan(const DecisionTypeInfo& info, std::vector<llama_token> tokens,
                                     const DecisionQuestionSpec& question) {
    DecisionTokenPlan out;
    for (std::size_t i = 0; i < tokens.size(); i++) {
        if (tokens[i] == info.token_marker) {
            out.plan.markers.push_back(i);
        }
    }
    if (out.plan.markers.size() != question.options.size()) {
        throw std::runtime_error("unexpected layout of the decision prompt");
    }
    out.plan.pointer = static_cast<long>(tokens.size()) - 1;
    out.tokens        = std::move(tokens);
    return out;
}

// Builds the Omni read plan from media metadata prepared by DecisionExec.
DecisionTokenPlan buildD1OmniTokenPlan(const DecisionTypeInfo& info, const llama_vocab* vocab, const json& state,
                                        const std::vector<DecisionQuestionSpec>& questions,
                                        const DecisionQuestionSpec& question, std::size_t variant,
                                        const DecisionMediaInfo& media) {
    static const std::string kD1OmniSep         = "<<d1omni:sep>>";
    static const std::string kD1OmniMarkState   = "<<d1omni:state>>";
    static const std::string kD1OmniMarkQuestion = "<<d1omni:question>>";
    static const std::string kD1OmniMarkOption   = "<<d1omni:option>>";
    static constexpr std::size_t kMaxTokens      = 16384;
    static constexpr std::size_t kMaxTokensImage = 896;
    static constexpr std::size_t kMaxTokensAudio = 15360;

    const auto invalid = std::runtime_error("unexpected layout of the decision prompt");

    std::string markers;
    for (std::size_t i = 0; i < media.n_files; i++) {
        markers += media.marker;
    }

    const std::string prompt =
        decisionRender(info, vocab, state, questions, question, variant, media.n_files, media.is_audio, media.marker);
    const std::vector<std::string> pieces = string_split(prompt, kD1OmniSep);
    if (pieces.empty() || pieces[0] != markers) {
        throw invalid;
    }

    std::size_t n_max = kMaxTokens;
    if (media.n_files > 0) {
        n_max = std::min(media.is_audio ? kMaxTokensAudio : kMaxTokensImage,
                          kMaxTokens - std::min(kMaxTokens, media.n_media_tokens));
        if (n_max < 64) {
            throw std::invalid_argument(
                string_format("the media take %zu of the %zu positions, send fewer images", media.n_media_tokens, kMaxTokens));
        }
    }

    const std::int64_t n_options      = static_cast<std::int64_t>(question.options.size());
    const std::int64_t n_budget       = std::max<std::int64_t>(96, std::min<std::int64_t>(24 * n_options + 32, static_cast<std::int64_t>(n_max) / 2));
    const std::int64_t n_option_max   = std::max<std::int64_t>(2, (n_budget - 3 * n_options) / n_options);
    const std::int64_t n_question_max = std::max<std::int64_t>(16, n_budget);

    std::vector<llama_token> head, body, tail;
    bool has_state = false;
    for (std::size_t i_piece = 1; i_piece < pieces.size(); i_piece++) {
        std::string piece = pieces[i_piece];
        std::int64_t n_piece_max = -1;
        bool is_state = false;
        if (piece.rfind(kD1OmniMarkState, 0) == 0) {
            piece    = piece.substr(kD1OmniMarkState.size());
            is_state = true;
        } else if (piece.rfind(kD1OmniMarkQuestion, 0) == 0) {
            piece       = piece.substr(kD1OmniMarkQuestion.size());
            n_piece_max = n_question_max;
        } else if (piece.rfind(kD1OmniMarkOption, 0) == 0) {
            piece       = piece.substr(kD1OmniMarkOption.size());
            n_piece_max = n_option_max;
        }

        std::vector<llama_token> tokens = common_tokenize(vocab, piece, false, true);
        if (n_piece_max >= 0 && static_cast<std::int64_t>(tokens.size()) > n_piece_max) {
            tokens.resize(static_cast<std::size_t>(n_piece_max));
        }

        if (is_state) {
            if (has_state) {
                throw invalid;
            }
            body      = std::move(tokens);
            has_state = true;
        } else {
            std::vector<llama_token>& dst = has_state ? tail : head;
            dst.insert(dst.end(), tokens.begin(), tokens.end());
        }
    }
    if (!has_state) {
        throw invalid;
    }

    const std::size_t n_room = n_max - std::min(n_max, head.size() + tail.size());
    body.resize(std::min(body.size(), n_room));

    std::vector<llama_token> tokens = std::move(head);
    tokens.insert(tokens.end(), body.begin(), body.end());
    tokens.insert(tokens.end(), tail.begin(), tail.end());
    tokens.resize(std::min(tokens.size(), n_max));

    DecisionTokenPlan out;
    for (std::size_t i = 0; i < tokens.size(); i++) {
        if (tokens[i] == info.token_marker) {
            out.plan.markers.push_back(media.n_media_tokens + i);
        }
    }
    if (static_cast<std::int64_t>(out.plan.markers.size()) != n_options) {
        throw std::invalid_argument("the options do not fit in the context");
    }

    out.plan.column = static_cast<int>(question.type);
    out.tokens       = std::move(tokens); // DecisionExec prepends the media embeddings ahead of these
    return out;
}

} // namespace

DecisionTokenPlan buildDecisionTokenPlan(const DecisionTypeInfo& info, const llama_vocab* vocab, const json& state,
                                          const std::vector<DecisionQuestionSpec>& questions,
                                          const DecisionQuestionSpec& question, std::size_t variant,
                                          const DecisionMediaInfo& media) {
    if (info.type == COMMON_DECISION_TYPE_LFM2_D1_OMNI) {
        return buildD1OmniTokenPlan(info, vocab, state, questions, question, variant, media);
    }

    const std::size_t n_images = info.canUseImages() ? media.n_files : 0;
    const std::string prompt   = decisionRender(info, vocab, state, questions, question, variant, n_images, false, media.marker);

    DecisionTokenPlan out;

    // Label-family scores come from the final position, regardless of media placement.
    if (info.type == COMMON_DECISION_TYPE_OPENJEV || info.type == COMMON_DECISION_TYPE_GRANITE_SWITCH ||
        info.type == COMMON_DECISION_TYPE_LEV || info.type == COMMON_DECISION_TYPE_PPLX_DECIDER ||
        info.type == COMMON_DECISION_TYPE_VLLM_D3) {
        const std::size_t n_outputs = decisionNOutputs(info.scoringType(), question.type, question.options.size());
        out.plan.labels.assign(info.labels.begin(), info.labels.begin() + static_cast<long>(n_outputs));
    }
    if (info.type == COMMON_DECISION_TYPE_LFM2_D1 || info.isLfm3D1()) {
        std::vector<std::string> texts;
        std::vector<std::vector<llama_token>> groups;
        decisionD1Labels(info, vocab, question, texts, groups);
        for (const auto& group : groups) {
            out.plan.labels.insert(out.plan.labels.end(), group.begin(), group.end());
            out.plan.label_groups.push_back(group.size());
        }
    }

    // Omni spoken instructions follow state media and require mtmd tokenization.
    const bool is_spoken = decisionIsSpoken(question.instructions);
    if (n_images > 0 || is_spoken) {
        // mtmd_tokenize preserves marker placement among interleaved text and media.
        out.needs_mtmd_tokenize = true;
        out.prompt_text         = prompt;
        return out;
    }

    std::vector<llama_token> tokens = common_tokenize(vocab, prompt, false, true);
    if (info.type == COMMON_DECISION_TYPE_LAYA) {
        return buildLayaTokenPlan(info, std::move(tokens), question);
    }
    if (info.type == COMMON_DECISION_TYPE_KEV) {
        return buildKevTokenPlan(info, std::move(tokens), question);
    }

    out.tokens = std::move(tokens);
    return out;
}

} // namespace qai_forge::llamacpp_decision
