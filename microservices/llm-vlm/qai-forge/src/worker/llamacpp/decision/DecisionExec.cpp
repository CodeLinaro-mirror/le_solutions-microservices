// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "DecisionExec.h"

#ifdef QAI_FORGE_LLAMACPP_MTMD
#include "mtmd-helper.h"
#endif

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <unordered_set>

namespace qai_forge::llamacpp_decision {

namespace {

// Non-causal models may have no KV memory; clear only when present.
void guardedKvClear(llama_context* ctx) {
    if (llama_memory_t mem = llama_get_memory(ctx)) {
        llama_memory_clear(mem, /*data=*/true);
    }
}

// llama_decode / llama_process abort the whole worker (GGML_ASSERT) when a batch
// exceeds n_batch, so refuse such a prompt as a normal invalid request instead.
void checkBatchFits(llama_context* ctx, std::size_t n_tokens) {
    const std::size_t limit = llama_n_batch(ctx);
    if (n_tokens > limit) {
        throw std::invalid_argument("decision prompt is " + std::to_string(n_tokens) +
                                    " tokens, over the model's limit of " +
                                    std::to_string(limit));
    }
}

std::vector<uint8_t> mediaBytes(const std::vector<DecisionMediaRef>& refs,
                                std::size_t index,
                                const std::string& expected_kind) {
    if (index >= refs.size() || refs[index].index != index ||
        refs[index].kind != expected_kind || !refs[index].data ||
        refs[index].len == 0) {
        throw std::invalid_argument("invalid decision media reference");
    }
    return std::vector<uint8_t>(refs[index].data,
                                refs[index].data + refs[index].len);
}

// Convert descriptions to text, sorting keys when canonical_legend requires it.
json sortJsonKeysRecursive(const json& value) {
    if (value.is_object()) {
        std::vector<std::string> keys;
        keys.reserve(value.size());
        for (auto it = value.begin(); it != value.end(); ++it) {
            keys.push_back(it.key());
        }
        std::sort(keys.begin(), keys.end());
        json out = json::object();
        for (const auto& key : keys) {
            out[key] = sortJsonKeysRecursive(value.at(key));
        }
        return out;
    }
    if (value.is_array()) {
        json out = json::array();
        for (const auto& item : value) {
            out.push_back(sortJsonKeysRecursive(item));
        }
        return out;
    }
    return value;
}

std::string descriptionToText(bool canonical_legend, const json& description) {
    if (description.is_string()) {
        return description.get<std::string>();
    }
    if (description.is_null()) {
        return std::string();
    }
    if (canonical_legend) {
        return sortJsonKeysRecursive(description).dump();
    }
    return description.dump();
}

// Read the output form requested by the model-specific plan.
std::vector<float> readScores(llama_context* ctx,
                               const llama_model* model,
                               const DecisionReadPlan& plan,
                               long read_pos) {
    std::vector<float> scores;

    if (plan.needsLogits()) {
        const float* logits = llama_get_logits_ith(ctx, static_cast<int32_t>(read_pos));
        if (!logits) {
            throw std::runtime_error("the model could not evaluate the decision");
        }
        if (plan.label_groups.empty()) {
            scores.reserve(plan.labels.size());
            for (llama_token label : plan.labels) {
                scores.push_back(logits[label]);
            }
        } else {
            scores.reserve(plan.label_groups.size());
            std::size_t offset = 0;
            for (std::size_t group_size : plan.label_groups) {
                float best = -std::numeric_limits<float>::infinity();
                for (std::size_t g = 0; g < group_size; ++g) {
                    best = std::max(best, logits[plan.labels[offset + g]]);
                }
                offset += group_size;
                scores.push_back(best);
            }
        }
        return scores;
    }

    if (plan.pointer >= 0) {
        const float* q = llama_get_embeddings_ith(ctx, static_cast<int32_t>(plan.pointer));
        if (!q) {
            throw std::runtime_error("the model could not evaluate the decision");
        }
        const int32_t n_embd_out = llama_model_n_embd_out(model);
        const int32_t n_pointer = n_embd_out / 2;
        scores.reserve(plan.markers.size());
        for (std::size_t marker : plan.markers) {
            const float* k = llama_get_embeddings_ith(ctx, static_cast<int32_t>(marker));
            if (!k) {
                throw std::runtime_error("the model could not evaluate the decision");
            }
            double dot = 0.0;
            for (int32_t d = 0; d < n_pointer; ++d) {
                dot += static_cast<double>(q[d]) * static_cast<double>(k[n_pointer + d]);
            }
            scores.push_back(static_cast<float>(dot / std::sqrt(static_cast<double>(n_pointer))));
        }
        return scores;
    }

    scores.reserve(plan.markers.size());
    for (std::size_t marker : plan.markers) {
        const float* embd = llama_get_embeddings_ith(ctx, static_cast<int32_t>(marker));
        if (!embd) {
            throw std::runtime_error("the model could not evaluate the decision");
        }
        scores.push_back(embd[plan.column]);
    }
    return scores;
}

// Marker plans need embeddings at marked positions; label plans need final logits.
void runPlainBatch(llama_context* ctx,
                    const std::vector<llama_token>& tokens,
                    const DecisionReadPlan& plan) {
    if (tokens.empty()) {
        throw std::runtime_error("unexpected layout of the decision prompt");
    }
    checkBatchFits(ctx, tokens.size());

    llama_batch batch = llama_batch_init(static_cast<int32_t>(tokens.size()), 0, 1);
    const bool mark_every = plan.needsEmbd();
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        batch.token[i] = tokens[i];
        batch.pos[i] = static_cast<llama_pos>(i);
        batch.n_seq_id[i] = 1;
        batch.seq_id[i][0] = 0;
        batch.logits[i] = (mark_every || i + 1 == tokens.size()) ? 1 : 0;
    }
    batch.n_tokens = static_cast<int32_t>(tokens.size());

    llama_set_embeddings(ctx, mark_every);
    int32_t rc = llama_decode(ctx, batch);
    llama_batch_free(batch);
    if (rc != 0) {
        throw std::runtime_error("llama_decode failed");
    }
}

#ifdef QAI_FORGE_LLAMACPP_MTMD

// Omni media is encoded once per request and reused across questions.
struct OmniMediaEncoded {
    std::vector<float> embd;
    std::size_t n_tokens = 0;
    std::size_t n_embd = 0;
    bool is_audio = false;
};

OmniMediaEncoded encodeOmniMedia(DecisionExecContext& exec,
                                  const std::vector<std::vector<uint8_t>>& raw_media,
                                  const std::string& marker) {
    OmniMediaEncoded result;
    if (raw_media.empty()) {
        return result;
    }

    mtmd::bitmaps bitmaps;
    for (const auto& bytes : raw_media) {
        auto wrapper = mtmd_helper_bitmap_init_from_buf(
            exec.mtmd_ctx, bytes.data(), bytes.size(), /*placeholder=*/false,
            mtmd_helper_init_opt_default());
        if (!wrapper.bitmap) {
            throw std::invalid_argument("Failed to decode media item");
        }
        bitmaps.entries.emplace_back(wrapper.bitmap);
    }

    // Tokenize one marker per file to determine media kind and token count before rendering.
    std::string markers_text;
    for (std::size_t i = 0; i < raw_media.size(); ++i) {
        markers_text += marker;
    }

    mtmd::input_chunks chunks(mtmd_input_chunks_init());
    mtmd_input_text input_text;
    input_text.text = markers_text.c_str();
    input_text.text_len = markers_text.size();
    input_text.add_special = false;
    input_text.parse_special = true;

    auto bitmap_ptrs = bitmaps.c_ptr();
    int32_t tok_res = mtmd_tokenize(exec.mtmd_ctx, chunks.ptr.get(), &input_text,
                                     bitmap_ptrs.data(), bitmap_ptrs.size());
    if (tok_res != 0) {
        throw std::invalid_argument("mtmd_tokenize failed (code " + std::to_string(tok_res) + ")");
    }

    result.n_embd = static_cast<std::size_t>(llama_model_n_embd_inp(exec.model));
    const std::size_t chunk_count = mtmd_input_chunks_size(chunks.ptr.get());
    for (std::size_t i = 0; i < chunk_count; ++i) {
        const mtmd_input_chunk* chunk = mtmd_input_chunks_get(chunks.ptr.get(), i);
        const mtmd_input_chunk_type type = mtmd_input_chunk_get_type(chunk);
        if (type != MTMD_INPUT_CHUNK_TYPE_IMAGE && type != MTMD_INPUT_CHUNK_TYPE_AUDIO) {
            throw std::runtime_error("unexpected layout of the decision prompt");
        }
        result.is_audio = result.is_audio || (type == MTMD_INPUT_CHUNK_TYPE_AUDIO);

        int32_t enc_res = mtmd_encode_chunk(exec.mtmd_ctx, chunk);
        if (enc_res != 0) {
            throw std::runtime_error("mtmd_encode_chunk failed (code " + std::to_string(enc_res) + ")");
        }
        const float* embd = mtmd_get_output_embd(exec.mtmd_ctx);
        const std::size_t n_tok = mtmd_input_chunk_get_n_tokens(chunk);
        result.embd.insert(result.embd.end(), embd, embd + n_tok * result.n_embd);
        result.n_tokens += n_tok;
    }
    return result;
}

// mtmd handles interleaved media/text and builds a mixed batch. Re-tokenize
// each variant because its rendered prompt differs.
void runLabelFamilyMediaBatch(DecisionExecContext& exec,
                               const std::string& prompt_text,
                               const std::vector<const mtmd_bitmap*>& bitmap_ptrs,
                               long& out_last_idx,
                               long long& out_items) {
    mtmd::input_chunks chunks(mtmd_input_chunks_init());
    mtmd_input_text input_text;
    input_text.text = prompt_text.c_str();
    input_text.text_len = prompt_text.size();
    input_text.add_special = false;
    input_text.parse_special = true;

    int32_t tok_res = mtmd_tokenize(exec.mtmd_ctx, chunks.ptr.get(), &input_text,
                                     bitmap_ptrs.data(), bitmap_ptrs.size());
    if (tok_res != 0) {
        throw std::invalid_argument("mtmd_tokenize failed (code " + std::to_string(tok_res) + ")");
    }
    // Before encoding any media: the whole text + image/audio prompt is one batch.
    checkBatchFits(exec.ctx, mtmd_helper_get_n_tokens(chunks.ptr.get()));

    llama_batch_ext* batch = llama_batch_ext_init(exec.ctx);
    llama_pos pos = 0;
    long last_idx = -1;

    const std::size_t chunk_count = mtmd_input_chunks_size(chunks.ptr.get());
    for (std::size_t i = 0; i < chunk_count; ++i) {
        const mtmd_input_chunk* chunk = mtmd_input_chunks_get(chunks.ptr.get(), i);
        if (mtmd_input_chunk_get_type(chunk) == MTMD_INPUT_CHUNK_TYPE_TEXT) {
            std::size_t n_tok = 0;
            const llama_token* toks = mtmd_input_chunk_get_tokens_text(chunk, &n_tok);
            for (std::size_t t = 0; t < n_tok; ++t) {
                int32_t idx = llama_batch_ext_add_token(batch, 0, toks[t]);
                llama_pos p = pos++;
                llama_batch_ext_set_pos(batch, idx, &p);
                last_idx = idx;
            }
        } else {
            int32_t enc_res = mtmd_encode_chunk(exec.mtmd_ctx, chunk);
            if (enc_res != 0) {
                llama_batch_ext_free(batch);
                throw std::runtime_error("mtmd_encode_chunk failed (code " + std::to_string(enc_res) + ")");
            }
            const float* embd = mtmd_get_output_embd(exec.mtmd_ctx);
            const std::size_t n_tok = mtmd_input_chunk_get_n_tokens(chunk);
            const std::size_t n_embd = static_cast<std::size_t>(llama_model_n_embd_inp(exec.model));
            for (std::size_t r = 0; r < n_tok; ++r) {
                llama_embd row{embd + r * n_embd, 1, n_embd};
                int32_t idx = llama_batch_ext_add_embd(batch, 0, row);
                llama_pos p = pos++;
                llama_batch_ext_set_pos(batch, idx, &p);
                last_idx = idx;
            }
        }
    }

    if (last_idx < 0) {
        llama_batch_ext_free(batch);
        throw std::runtime_error("unexpected layout of the decision prompt");
    }
    llama_batch_ext_set_output_logits(batch, last_idx, true);

    llama_set_embeddings(exec.ctx, false);
    int32_t rc = llama_process(exec.ctx, LLAMA_PROCESS_TYPE_DECODE, batch);
    llama_batch_ext_free(batch);
    if (rc != 0) {
        throw std::runtime_error("llama_process failed");
    }

    out_last_idx = last_idx;
    out_items = static_cast<long long>(pos);
}

// Omni media embeddings precede question tokens, so read markers use offset positions.
void runOmniMediaBatch(DecisionExecContext& exec,
                        const OmniMediaEncoded& media,
                        const std::vector<llama_token>& text_tokens,
                        const DecisionReadPlan& plan,
                        long long& out_items) {
    std::unordered_set<std::size_t> marker_set(plan.markers.begin(), plan.markers.end());

    checkBatchFits(exec.ctx, media.n_tokens + text_tokens.size());

    llama_batch_ext* batch = llama_batch_ext_init(exec.ctx);
    llama_pos pos = 0;

    for (std::size_t r = 0; r < media.n_tokens; ++r) {
        llama_embd row{media.embd.data() + r * media.n_embd, 1, media.n_embd};
        int32_t idx = llama_batch_ext_add_embd(batch, 0, row);
        llama_pos p = pos++;
        llama_batch_ext_set_pos(batch, idx, &p);
        if (marker_set.count(static_cast<std::size_t>(idx))) {
            llama_batch_ext_set_output_embd(batch, idx, true);
        }
    }
    for (llama_token token : text_tokens) {
        int32_t idx = llama_batch_ext_add_token(batch, 0, token);
        llama_pos p = pos++;
        llama_batch_ext_set_pos(batch, idx, &p);
        if (marker_set.count(static_cast<std::size_t>(idx))) {
            llama_batch_ext_set_output_embd(batch, idx, true);
        }
    }

    llama_set_embeddings(exec.ctx, true);
    int32_t rc = llama_process(exec.ctx, LLAMA_PROCESS_TYPE_DECODE, batch);
    llama_batch_ext_free(batch);
    if (rc != 0) {
        throw std::runtime_error("llama_process failed");
    }

    out_items = static_cast<long long>(pos);
}

#endif // QAI_FORGE_LLAMACPP_MTMD

} // namespace

json executeDecisionRequest(DecisionExecContext& exec,
                             const DecisionTypeInfo& info,
                             const std::vector<DecisionQuestionSpec>& questions,
                             const json& state,
                             const json& decision,
                             const std::vector<DecisionMediaRef>& media_refs,
                             long long& out_input_tokens) {
    std::vector<std::vector<uint8_t>> raw_media;
    const json media_indices = decision.value("media_indices", json::array());
    raw_media.reserve(media_indices.size());
    for (const auto& value : media_indices) {
        if (!value.is_number_unsigned()) {
            throw std::invalid_argument("invalid decision media index");
        }
        const std::size_t index = value.get<std::size_t>();
        if (index >= media_refs.size()) {
            throw std::invalid_argument("decision media index is out of range");
        }
        raw_media.push_back(mediaBytes(media_refs, index, media_refs[index].kind));
    }

    const bool any_spoken = std::any_of(questions.begin(), questions.end(),
                                         [](const auto& q) { return decisionIsSpoken(q.instructions); });

#ifdef QAI_FORGE_LLAMACPP_MTMD
    if ((!raw_media.empty() || any_spoken) && !exec.mtmd_ctx) {
        throw std::runtime_error("This worker was not loaded with an mmproj projector");
    }
#else
    if (!raw_media.empty() || any_spoken) {
        throw std::runtime_error("This worker was built without MTMD support");
    }
#endif

    DecisionMediaInfo media;
    media.n_files = raw_media.size();

#ifdef QAI_FORGE_LLAMACPP_MTMD
    media.marker = exec.mtmd_ctx ? mtmd_default_marker() : std::string();

    OmniMediaEncoded omni_media;
    const bool is_omni = info.scoringType() == DecisionModelType::Lfm2D1Omni;
    if (is_omni && !raw_media.empty()) {
        omni_media = encodeOmniMedia(exec, raw_media, media.marker);
        media.n_media_tokens = omni_media.n_tokens;
        media.is_audio = omni_media.is_audio;
    }

    // Retokenize each prompt while reusing decoded media bitmaps.
    mtmd::bitmaps label_bitmaps;
    if (!raw_media.empty() && !is_omni) {
        for (const auto& bytes : raw_media) {
            auto wrapper = mtmd_helper_bitmap_init_from_buf(
                exec.mtmd_ctx, bytes.data(), bytes.size(), /*placeholder=*/false,
                mtmd_helper_init_opt_default());
            if (!wrapper.bitmap) {
                throw std::invalid_argument("Failed to decode media item");
            }
            label_bitmaps.entries.emplace_back(wrapper.bitmap);
        }
    }
#endif

    long long total_input_tokens = 0;
    json questions_json = json::object();

    for (const auto& question : questions) {
        const std::size_t n_variants = decisionNVariants(info, question);
        const std::size_t n_outputs =
            decisionNOutputs(info.scoringType(), question.type, question.options.size());
        (void)n_outputs; // validated by the host's formatDecisionAnswer() against variant_scores row size

#ifdef QAI_FORGE_LLAMACPP_MTMD
        // Omni spoken instructions follow state media in the mtmd input.
        mtmd::bitmaps spoken_bitmaps;
        const bool is_spoken = decisionIsSpoken(question.instructions);
        if (is_spoken) {
            const json audio = question.instructions.value("input_audio", json::object());
            if (!audio.contains("media_index") ||
                !audio["media_index"].is_number_unsigned()) {
                throw std::invalid_argument("spoken audio is missing its media reference");
            }
            const std::size_t audio_index = audio["media_index"].get<std::size_t>();
            const auto bytes = mediaBytes(media_refs, audio_index, "audio");
            auto wrapper      = mtmd_helper_bitmap_init_from_buf(exec.mtmd_ctx, bytes.data(), bytes.size(),
                                                                  /*placeholder=*/false, mtmd_helper_init_opt_default());
            if (!wrapper.bitmap) {
                throw std::invalid_argument("Failed to decode media item");
            }
            spoken_bitmaps.entries.emplace_back(wrapper.bitmap);
        }
#endif

        std::vector<std::vector<float>> variant_scores(n_variants);

        for (std::size_t variant = 0; variant < n_variants; ++variant) {
            DecisionTokenPlan token_plan =
                buildDecisionTokenPlan(info, exec.vocab, state, questions, question, variant, media);

            guardedKvClear(exec.ctx);

            std::vector<float> scores;
            long read_pos = -1;

            if (token_plan.needs_mtmd_tokenize) {
#ifdef QAI_FORGE_LLAMACPP_MTMD
                auto bitmap_ptrs = label_bitmaps.c_ptr();
                if (is_spoken) {
                    const auto spoken_ptrs = spoken_bitmaps.c_ptr();
                    bitmap_ptrs.insert(bitmap_ptrs.end(), spoken_ptrs.begin(), spoken_ptrs.end());
                }
                long last_idx = -1;
                long long items = 0;
                runLabelFamilyMediaBatch(exec, token_plan.prompt_text, bitmap_ptrs, last_idx, items);
                read_pos = last_idx;
                total_input_tokens += items;
#else
                throw std::runtime_error("This worker was built without MTMD support");
#endif
            } else if (media.n_media_tokens > 0 &&
                       info.scoringType() == DecisionModelType::Lfm2D1Omni) {
#ifdef QAI_FORGE_LLAMACPP_MTMD
                long long items = 0;
                runOmniMediaBatch(exec, omni_media, token_plan.tokens, token_plan.plan, items);
                total_input_tokens += items;
#else
                throw std::runtime_error("This worker was built without MTMD support");
#endif
            } else {
                runPlainBatch(exec.ctx, token_plan.tokens, token_plan.plan);
                read_pos = static_cast<long>(token_plan.tokens.size()) - 1;
                total_input_tokens += static_cast<long long>(token_plan.tokens.size());
            }

            scores = readScores(exec.ctx, exec.model, token_plan.plan, read_pos);
            variant_scores[variant] = std::move(scores);
        }

        // Return raw logits/embeddings; the host scores them using request types.
        json qjson;
        json options_json = json::array();
        for (const auto& opt : question.options) {
            json ojson;
            ojson["key"] = opt.key;
            ojson["description_text"] = descriptionToText(info.canonical_legend, opt.description);
            options_json.push_back(std::move(ojson));
        }
        qjson["options"] = std::move(options_json);
        qjson["variant_scores"] = variant_scores;

        questions_json[question.name] = std::move(qjson);
    }

    out_input_tokens = total_input_tokens;

    json temperatures_json = json::object();
    for (const auto& [key, value] : info.temperatures) {
        temperatures_json[key] = value;
    }
    json score_bias_json = json::object();
    for (const auto& [n_outputs, bias] : info.score_bias) {
        score_bias_json[std::to_string(n_outputs)] = bias;
    }

    json result;
    result["model_type"] = decisionModelTypeName(info.scoringType());
    result["has_media"] = media.n_files > 0;
    result["temperatures"] = std::move(temperatures_json);
    result["score_bias"] = std::move(score_bias_json);
    result["questions"] = std::move(questions_json);
    return result;
}

} // namespace qai_forge::llamacpp_decision
