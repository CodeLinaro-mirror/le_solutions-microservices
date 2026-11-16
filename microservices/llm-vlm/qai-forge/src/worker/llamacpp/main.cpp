// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

// ─────────────────────────────────────────────────────────────────────────────
// llamacpp-inference-worker — llama.cpp Inference Subprocess
//
// Spawned by LlamaCppWorkerManager (via InferenceWorkerManager with
// process_type "llamacpp"). Talks directly to libllama — no llama-server
// subprocess, no HTTP/SSE. IPC is JSON Lines over a Unix Domain Socket
// (socketpair), mirroring litert-lm-inference-worker's protocol exactly.
//
//   Startup sequence:
//     1. Worker sends READY (socket connected, binary loaded)
//     2. Parent sends INIT { model, config_file }
//        config_file is a small JSON sidecar {model_path, context_size,
//        n_gpu_layers} written by LlamaCppBackend::loadModel() — not the
//        raw .gguf path.
//     3. Worker loads the GGUF model + context via libllama
//     4. Worker sends READY (model loaded, ready for inference)
//
//   Inference sequence (per request), via createStructuredExecuteCommand():
//     1. Parent sends EXECUTE { event_id, messages, tools, streaming,
//        max_tokens, temperature, top_p, top_k, presence_penalty,
//        frequency_penalty, media_refs? }
//     2. Worker clears the KV cache, renders messages/tools through the
//        model's own embedded chat template (common_chat_templates_apply),
//        tokenizes, and decodes token-by-token. If media_refs are present
//        and an mmproj projector was loaded (QAI_FORGE_LLAMACPP_MTMD build),
//        a media marker is injected into the last message before rendering
//        and the prefill goes through libmtmd instead of plain llama_tokenize.
//     3. Worker sends TOKEN { event_id, content } per emitted piece
//     4. Worker sends DONE { event_id, finish_reason }
//     5. Worker sends READY (ready for next request)
//
//   RESET clears the KV cache. SAVE_KV/RESTORE_KV are not supported in the
//   MVP — acked with READY anyway, matching litert-lm-inference-worker's stub.
//
// Socket FD is passed via LLM_SOCKET_FD. PROMPT_SHM_FD/PROMPT_SHM_BYTES are
// mapped for parity with InferenceWorkerManager's contract but go unused
// here: the structured EXECUTE command carries messages/tools inline, not
// via the shm-backed prompt_ref path used by the plain-text EXECUTE variant.
// IMAGE_SHM_FD/IMAGE_SHM_BYTES map the shared-memory region used by
// EXECUTE's "media_refs" entries — mirrors vlm-worker's image transport.
// ─────────────────────────────────────────────────────────────────────────────

#include "qai_forge/utils/Logger.h"
#include <nlohmann/json.hpp>

#include <string>
#include <vector>
#include <stdexcept>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <csignal>
#include <cerrno>
#include <fstream>
#include <thread>
#include <algorithm>
#include <iterator>
#include <memory>
#include <unordered_set>
#include <utility>

// POSIX
#include <unistd.h>
#include <sys/mman.h>

// llama.cpp direct API
#include "llama.h"
#include "ggml.h"
#include "ggml-backend.h"
#include "common/common.h"
#include "common/sampling.h"
#include "common/chat.h"
#include "common/log.h"
#include "common/json.h"

// libmtmd: vision/--mmproj support. Only linked in when the build found
// libmtmd (see qai-forge/CMakeLists.txt) — absent, this worker is text-only.
#ifdef QAI_FORGE_LLAMACPP_MTMD
#include "mtmd.h"
#include "mtmd-helper.h"
#endif

// Handles one-pass decision scoring via POST /v1/systemone.
#include "decision/DecisionExec.h"

using json = nlohmann::ordered_json;

// ─────────────────────────────────────────────────────────────────────────────
// Output-channel filter
//
// Some Gemma llama.cpp templates can emit private channel blocks such as:
//
//   <|channel>thought
//   ...
//   <channel|>final answer
//
// These blocks are model-internal reasoning and must not leak in Chat output.
// The filter is stream-safe: markers can be split across token pieces.
// ─────────────────────────────────────────────────────────────────────────────

namespace {

using MediaRefView = qai_forge::llamacpp_decision::DecisionMediaRef;

bool resolveMediaRefs(const json& refs,
                      const uint8_t* shared_memory,
                      std::size_t shared_memory_bytes,
                      std::vector<MediaRefView>& media,
                      std::string& error) {
    media.clear();
    error.clear();
    if (!refs.is_array()) {
        error = "media_refs must be an array";
        return false;
    }
    if (!refs.empty() && shared_memory == nullptr) {
        error = "Media shared memory is not available";
        return false;
    }

    std::unordered_set<std::size_t> seen;
    std::vector<std::pair<std::size_t, std::size_t>> ranges;
    media.resize(refs.size());
    for (const auto& ref : refs) {
        if (!ref.is_object() ||
            !ref.contains("index") || !ref["index"].is_number_unsigned() ||
            !ref.contains("kind") || !ref["kind"].is_string() ||
            !ref.contains("offset") || !ref["offset"].is_number_unsigned() ||
            !ref.contains("len") || !ref["len"].is_number_unsigned()) {
            error = "Invalid media_ref shape";
            media.clear();
            return false;
        }

        const std::size_t index = ref["index"].get<std::size_t>();
        const std::string kind = ref["kind"].get<std::string>();
        const std::size_t offset = ref["offset"].get<std::size_t>();
        const std::size_t len = ref["len"].get<std::size_t>();

        if (index >= refs.size() || !seen.insert(index).second ||
            (kind != "image" && kind != "audio") || len == 0 ||
            offset > shared_memory_bytes || len > shared_memory_bytes - offset) {
            error = "Invalid media_ref bounds or index";
            media.clear();
            return false;
        }

        media[index] = MediaRefView{index, kind, shared_memory + offset, len};
        ranges.emplace_back(offset, len);
    }

    for (std::size_t index = 0; index < media.size(); ++index) {
        if (!seen.count(index)) {
            error = "Missing media_ref index";
            media.clear();
            return false;
        }
    }

    std::sort(ranges.begin(), ranges.end(),
              [](const auto& lhs, const auto& rhs) {
                  return lhs.first < rhs.first;
              });
    for (std::size_t index = 1; index < ranges.size(); ++index) {
        const std::size_t previous_end =
            ranges[index - 1].first + ranges[index - 1].second;
        if (ranges[index].first < previous_end) {
            error = "Overlapping media_ref ranges";
            media.clear();
            return false;
        }
    }
    return true;
}

bool buildMarkerPlan(json& messages,
                     const std::vector<MediaRefView>& media_refs,
                     const std::string& marker,
                     std::vector<MediaRefView>& marker_plan,
                     std::string& error) {
    marker_plan.clear();
    error.clear();
    if (!messages.is_array()) {
        error = "messages must be an array";
        return false;
    }

    std::unordered_set<std::size_t> used;
    for (auto& message : messages) {
        if (!message.is_object() || !message.contains("content") ||
            !message["content"].is_array()) {
            continue;
        }
        for (auto& part : message["content"]) {
            if (!part.is_object() || part.value("type", "") != "qai_media_ref") {
                continue;
            }
            if (!part.contains("index") || !part["index"].is_number_unsigned()) {
                error = "Invalid qai_media_ref placeholder";
                return false;
            }
            const std::size_t index = part["index"].get<std::size_t>();
            if (index >= media_refs.size() || !used.insert(index).second) {
                error = "Invalid or duplicate qai_media_ref index";
                return false;
            }
            marker_plan.push_back(media_refs[index]);
            part = {{"type", "text"}, {"text", marker}};
        }
    }

    if (used.size() != media_refs.size()) {
        error = "media_refs contains an item without a prompt marker";
        return false;
    }
    return true;
}

struct OutputChannelFilterState {
    bool in_channel = false;
    std::string carry;
    std::string active_end;
};

struct OutputChannelMarker {
    std::string begin;
    std::string end;
};

const std::vector<OutputChannelMarker> kOutputChannelMarkers = {
    {"<|channel>thought", "<channel|>"},
    {"<|channel>analysis", "<channel|>"},
    {"<channel>", "</channel>"},
};

size_t longestSuffixPrefix(const std::string& data, const std::string& token) {
    if (token.empty()) {
        return 0;
    }
    const size_t max_len = std::min(token.size() - 1, data.size());
    for (size_t len = max_len; len > 0; --len) {
        if (data.compare(data.size() - len, len, token, 0, len) == 0) {
            return len;
        }
    }
    return 0;
}

size_t longestOutputChannelBeginSuffix(const std::string& data) {
    size_t best = 0;
    for (const auto& marker : kOutputChannelMarkers) {
        best = std::max(best, longestSuffixPrefix(data, marker.begin));
    }
    return best;
}

std::string filterOutputChannelBlocks(
    const std::string& chunk,
    OutputChannelFilterState& state) {
    std::string data = state.carry + chunk;
    state.carry.clear();

    std::string out;
    size_t pos = 0;
    while (pos < data.size()) {
        if (state.in_channel) {
            const size_t end_pos = data.find(state.active_end, pos);
            if (end_pos == std::string::npos) {
                const size_t suffix = longestSuffixPrefix(data, state.active_end);
                if (suffix > 0) {
                    state.carry = data.substr(data.size() - suffix);
                }
                return out;
            }
            pos = end_pos + state.active_end.size();
            state.in_channel = false;
            state.active_end.clear();
            continue;
        }

        size_t best_pos = std::string::npos;
        const OutputChannelMarker* best_marker = nullptr;
        for (const auto& marker : kOutputChannelMarkers) {
            const size_t marker_pos = data.find(marker.begin, pos);
            if (marker_pos != std::string::npos
                && (best_marker == nullptr || marker_pos < best_pos)) {
                best_pos = marker_pos;
                best_marker = &marker;
            }
        }

        if (!best_marker) {
            const size_t suffix = longestOutputChannelBeginSuffix(data);
            if (suffix > 0) {
                out.append(data, pos, data.size() - pos - suffix);
                state.carry = data.substr(data.size() - suffix);
            } else {
                out.append(data, pos, std::string::npos);
            }
            return out;
        }

        out.append(data, pos, best_pos - pos);
        pos = best_pos + best_marker->begin.size();
        state.in_channel = true;
        state.active_end = best_marker->end;
    }

    return out;
}

std::string flushOutputChannelFilter(OutputChannelFilterState& state) {
    if (state.in_channel) {
        state.carry.clear();
        return "";
    }
    std::string out = std::move(state.carry);
    state.carry.clear();
    return out;
}

} // namespace

// ─────────────────────────────────────────────────────────────────────────────
// IPC helpers — identical shape to litert-lm-inference-worker/main.cpp
// ─────────────────────────────────────────────────────────────────────────────

static int g_sock_fd = -1;

static uint8_t* g_prompt_shm_ptr   = nullptr;
static size_t   g_prompt_shm_bytes = 0;

static uint8_t* g_image_shm_ptr   = nullptr;
static size_t   g_image_shm_bytes = 0;

// Set (async-signal-safe: only writes a sig_atomic_t) by the SIGTERM handler
// installed in main(). Checked by readMessage() when a blocking read() is
// interrupted (EINTR) so a signal arriving from a source other than the
// parent's own IPC SHUTDOWN message (e.g. a container runtime or external
// supervisor killing this worker PID directly) still routes through the
// same graceful cleanup path at the bottom of main() instead of being
// terminated abruptly by SIGTERM's default (process-killing) disposition.
static volatile sig_atomic_t g_shutdown_requested = 0;

static void handleTermSignal(int /*signum*/) {
    // Signal handlers must only call async-signal-safe functions. Setting a
    // sig_atomic_t is the one safe thing to do here — all real work happens
    // later on the main thread once it observes this flag.
    g_shutdown_requested = 1;
}

static void sendMessage(const json& msg) {
    // error_handler_t::replace: defense-in-depth against malformed UTF-8
    // slipping into a text field (see validateUtf8PrefixLen() below for the
    // primary fix) — degrade to a replacement character instead of
    // nlohmann::json throwing type_error and crashing this process.
    std::string line = msg.dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
    ssize_t written = ::write(g_sock_fd, line.c_str(), line.size());
    if (written < 0) {
        // Fatal — parent closed socket
        ::_exit(1);
    }
}

// Returns the length of the longest prefix of `text` that is complete,
// well-formed UTF-8. A detokenized piece can legitimately end mid-codepoint
// — some vocabularies split a multi-byte UTF-8 character across adjacent
// tokens — so the caller holds back any trailing incomplete sequence and
// prepends it to the next piece rather than emitting it immediately.
static size_t validateUtf8PrefixLen(const std::string& text) {
    size_t len = text.size();
    if (len == 0) return 0;

    for (size_t i = 1; i <= 4 && i <= len; ++i) {
        unsigned char c = static_cast<unsigned char>(text[len - i]);
        if ((c & 0xE0) == 0xC0) {        // 2-byte sequence lead
            if (i < 2) return len - i;
            break;
        } else if ((c & 0xF0) == 0xE0) { // 3-byte sequence lead
            if (i < 3) return len - i;
            break;
        } else if ((c & 0xF8) == 0xF0) { // 4-byte sequence lead
            if (i < 4) return len - i;
            break;
        } else if ((c & 0xC0) != 0x80) {
            // Not a continuation byte: the sequence (if any) already ended.
            break;
        }
    }
    return len;
}

// Thrown by readMessage() when g_shutdown_requested was observed instead of
// a parsed message, so the main loop can distinguish "time to shut down
// gracefully" from a real protocol/IO error.
struct ShutdownRequested {};

static json readMessage() {
    static std::string read_buf;
    char chunk[65536];
    while (true) {
        size_t newline_pos = read_buf.find('\n');
        if (newline_pos != std::string::npos) {
            std::string line = read_buf.substr(0, newline_pos);
            read_buf.erase(0, newline_pos + 1);
            return json::parse(line);
        }

        ssize_t n = ::read(g_sock_fd, chunk, sizeof(chunk));
        if (n < 0) {
            if (errno == EINTR) {
                // Interrupted by a signal (not necessarily SIGTERM) — not
                // EOF. Previously this branch was folded into `n <= 0` and
                // treated identically to a real EOF, causing an abrupt
                // ::_exit(0) that skipped the cleanup block at the bottom of
                // main() (mtmd_free/chat_templates.reset()/llama_free/
                // llama_model_free) on ANY interrupting signal.
                if (g_shutdown_requested) {
                    throw ShutdownRequested{};
                }
                continue;
            }
            // Genuine read() error (not EINTR, not EOF) — fatal, as before.
            ::_exit(1);
        }
        if (n == 0) {
            // True EOF — parent closed the socket. This remains an
            // immediate, abrupt exit: the parent is gone, so there is no
            // socket left to report a clean SHUTDOWN handshake over, and no
            // further IPC is possible. (Hexagon DSP teardown via the normal
            // cleanup block still can't run in this path, same as before
            // this fix — the parent-closed-socket case is unchanged.)
            ::_exit(0);
        }
        read_buf.append(chunk, static_cast<size_t>(n));
    }
}

static void sendReady(const std::string& command_id = "",
                      bool supports_image = false,
                      bool supports_audio = false) {
    json msg = {{"type", "READY"}};
    if (!command_id.empty()) msg["command_id"] = command_id;
    msg["supports_image"] = supports_image;
    msg["supports_audio"] = supports_audio;
    sendMessage(msg);
}

static void sendError(const std::string& event_id,
                      const std::string& message,
                      const std::string& code = "") {
    json msg = {
        {"type", "ERROR"},
        {"event_id", event_id},
        {"message", message}
    };
    if (!code.empty()) msg["code"] = code;
    sendMessage(msg);
}

// ─────────────────────────────────────────────────────────────────────────────
// LlamaCppSession — owns the loaded model/context for this worker process
// ─────────────────────────────────────────────────────────────────────────────

struct LlamaCppSession {
    std::string model_path;
    std::string mmproj_path;
    int         context_size = 4096;
    int         n_gpu_layers = 0;
    bool        clip_npu = false;
    std::string flash_attn_type = "disabled";
    std::vector<float> tensor_split;

    llama_model*        model = nullptr;
    llama_context*      ctx   = nullptr;
    const llama_vocab*  vocab = nullptr;
    common_chat_templates_ptr chat_templates;

#ifdef QAI_FORGE_LLAMACPP_MTMD
    mtmd_context* mtmd_ctx = nullptr;
    bool mtmd_supports_vision = false;
    bool mtmd_supports_audio = false;
#endif

    bool loaded = false;

    // Initialized on first use; failures are retried rather than cached.
    std::unique_ptr<qai_forge::llamacpp_decision::DecisionTypeInfo> decision_type;
};

static bool sessionSupportsImage(const LlamaCppSession& sess) {
#ifdef QAI_FORGE_LLAMACPP_MTMD
    return sess.mtmd_ctx != nullptr && sess.mtmd_supports_vision;
#else
    (void)sess;
    return false;
#endif
}

static bool sessionSupportsAudio(const LlamaCppSession& sess) {
#ifdef QAI_FORGE_LLAMACPP_MTMD
    return sess.mtmd_ctx != nullptr && sess.mtmd_supports_audio;
#else
    (void)sess;
    return false;
#endif
}

// ─────────────────────────────────────────────────────────────────────────────
// loadModel — parse the JSON sidecar config_file and load the GGUF model
// ─────────────────────────────────────────────────────────────────────────────

static bool loadModel(LlamaCppSession& sess, const std::string& config_file) {
    std::ifstream in(config_file);
    if (!in) {
        LOG_ERROR("[LlamaCppWorker] Failed to open config_file: " << config_file);
        return false;
    }
    json cfg;
    try {
        in >> cfg;
    } catch (const std::exception& e) {
        LOG_ERROR("[LlamaCppWorker] Failed to parse config_file: " << e.what());
        return false;
    }

    sess.model_path   = cfg.value("model_path", "");
    sess.mmproj_path  = cfg.value("mmproj_path", "");
    sess.context_size = cfg.value("context_size", 4096);
    sess.n_gpu_layers  = cfg.value("n_gpu_layers", 0);
    sess.clip_npu        = cfg.value("clip_npu", false);
    sess.flash_attn_type = cfg.value("flash_attn_type", std::string("disabled"));
    if (cfg.contains("tensor_split") && cfg["tensor_split"].is_array()) {
        for (const auto& v : cfg["tensor_split"]) {
            if (v.is_number()) sess.tensor_split.push_back(v.get<float>());
        }
    }

    if (sess.model_path.empty()) {
        LOG_ERROR("[LlamaCppWorker] config_file missing model_path: " << config_file);
        return false;
    }

    ggml_backend_load_all();

    llama_model_params model_params = llama_model_default_params();
    model_params.n_gpu_layers = sess.n_gpu_layers;
    // tensor_split is a caller-owned const float*, size llama_max_devices().
    std::vector<float> tensor_split_buf;
    if (!sess.tensor_split.empty()) {
        const size_t max_devices = llama_max_devices();
        const size_t n = std::min(sess.tensor_split.size(), max_devices);
        if (sess.tensor_split.size() > max_devices) {
            LOG_WARN("[LlamaCppWorker] tensor_split has " << sess.tensor_split.size()
                     << " entries, truncating to " << max_devices);
        }
        tensor_split_buf.assign(max_devices, 0.0f);
        std::copy(sess.tensor_split.begin(), sess.tensor_split.begin() + n,
                  tensor_split_buf.begin());
        model_params.tensor_split = tensor_split_buf.data();
    }

    sess.model = llama_model_load_from_file(sess.model_path.c_str(), model_params);
    if (!sess.model) {
        LOG_ERROR("[LlamaCppWorker] Failed to load model: " << sess.model_path);
        return false;
    }

    sess.vocab = llama_model_get_vocab(sess.model);

    // GGML_DEFAULT_N_THREADS (4) leaves cores idle on multi-core boards —
    // use all detected cores for CPU-side work (sampling, any op the NPU
    // backend doesn't cover, and the CLIP encoder's own CPU fallback).
    const unsigned int hw_threads = std::thread::hardware_concurrency();
    const int n_threads = hw_threads > 0 ? static_cast<int>(hw_threads) : 4;

    llama_context_params ctx_params = llama_context_default_params();
    ctx_params.n_ctx   = sess.context_size;
    ctx_params.n_batch = sess.context_size;
    ctx_params.n_threads       = n_threads;
    ctx_params.n_threads_batch = n_threads;

    sess.ctx = llama_init_from_model(sess.model, ctx_params);
    if (!sess.ctx) {
        LOG_ERROR("[LlamaCppWorker] Failed to create context for: " << sess.model_path);
        llama_model_free(sess.model);
        sess.model = nullptr;
        return false;
    }

    // Empty override => reads the model's own embedded jinja template
    // (llama_model_chat_template()) rather than a server-supplied one.
    sess.chat_templates = common_chat_templates_init(sess.model, "");
    if (!sess.chat_templates) {
        LOG_ERROR("[LlamaCppWorker] Failed to init chat templates for: " << sess.model_path);
        llama_free(sess.ctx);
        sess.ctx = nullptr;
        llama_model_free(sess.model);
        sess.model = nullptr;
        return false;
    }

    sess.loaded = true;
    LOG_INFO("[LlamaCppWorker] Model loaded: " << sess.model_path
             << " ctx=" << sess.context_size << " ngl=" << sess.n_gpu_layers);

#ifdef QAI_FORGE_LLAMACPP_MTMD
    // Load the paired mmproj projector, if any. A missing/failed projector
    // is not fatal to model load — the worker just stays text-only, since
    // the same GGUF can be used with or without an image in a given request.
    if (!sess.mmproj_path.empty()) {
        mtmd_context_params mtmd_params = mtmd_context_params_default();
        mtmd_params.use_gpu = sess.clip_npu;
        if (sess.flash_attn_type == "auto") {
            mtmd_params.flash_attn_type = LLAMA_FLASH_ATTN_TYPE_AUTO;
        } else if (sess.flash_attn_type == "enabled" || sess.flash_attn_type == "on") {
            mtmd_params.flash_attn_type = LLAMA_FLASH_ATTN_TYPE_ENABLED;
        } else if (sess.flash_attn_type == "disabled" || sess.flash_attn_type == "off") {
            mtmd_params.flash_attn_type = LLAMA_FLASH_ATTN_TYPE_DISABLED;
        } else {
            // Bad string in geniex.json shouldn't fail model load —
            // default to DISABLED instead.
            LOG_WARN("[LlamaCppWorker] Unrecognized flash_attn_type '" << sess.flash_attn_type
                     << "', defaulting to DISABLED");
            mtmd_params.flash_attn_type = LLAMA_FLASH_ATTN_TYPE_DISABLED;
        }
        mtmd_params.n_threads = n_threads;
        sess.mtmd_ctx = mtmd_init_from_file(sess.mmproj_path.c_str(), sess.model, mtmd_params);
        if (!sess.mtmd_ctx) {
            LOG_WARN("[LlamaCppWorker] Failed to init mtmd context from mmproj: "
                     << sess.mmproj_path << " — continuing text-only");
        } else {
            sess.mtmd_supports_vision = mtmd_support_vision(sess.mtmd_ctx);
            sess.mtmd_supports_audio = mtmd_support_audio(sess.mtmd_ctx);
            LOG_INFO("[LlamaCppWorker] mmproj loaded: " << sess.mmproj_path);
        }
    }
#endif

    return true;
}

// ─────────────────────────────────────────────────────────────────────────────
// resetKvCache — FULL_RECOMPUTE: every EXECUTE/RESET starts from a clean
// context (see the migration plan's scope decision — no incremental KV
// reuse across turns in the MVP).
// ─────────────────────────────────────────────────────────────────────────────

static void resetKvCache(LlamaCppSession& sess) {
    if (sess.ctx) {
        llama_memory_clear(llama_get_memory(sess.ctx), /*data=*/true);
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// handleExecute — render the prompt via the chat template, decode, sample,
// and stream tokens back over the socket.
// ─────────────────────────────────────────────────────────────────────────────

static void handleExecute(LlamaCppSession& sess, const json& cmd) {
    std::string event_id = cmd.value("event_id", "");

    if (!sess.loaded || !sess.ctx) {
        sendError(event_id, "Model not loaded");
        sendReady();
        return;
    }

    int   max_tokens        = cmd.value("max_tokens", 512);
    float temperature       = cmd.value("temperature", 0.7f);
    float top_p             = cmd.value("top_p", 0.9f);
    int   top_k             = cmd.value("top_k", 40);
    float presence_penalty  = cmd.value("presence_penalty", 0.0f);
    float frequency_penalty = cmd.value("frequency_penalty", 0.0f);
    float repetition_penalty = cmd.value("repetition_penalty", 1.1f);
    // common_sampler_init() throws if penalty_repeat isn't finite and > 0 —
    // guard against a bad client value crashing the whole worker process.
    if (!std::isfinite(repetition_penalty) || repetition_penalty <= 0.0f) {
        LOG_WARN("[LlamaCppWorker] Invalid repetition_penalty=" << repetition_penalty
            << ", falling back to 1.1");
        repetition_penalty = 1.1f;
    }

    resetKvCache(sess);

    std::vector<MediaRefView> media_refs;
    if (cmd.contains("media_refs")) {
        if (!cmd["media_refs"].is_array()) {
            sendError(event_id, "media_refs must be an array", "invalid_request");
            sendReady();
            return;
        }
        std::string media_error;
        if (!resolveMediaRefs(
                cmd["media_refs"],
                g_image_shm_ptr,
                g_image_shm_bytes,
                media_refs,
                media_error)) {
            sendError(event_id, media_error, "invalid_request");
            sendReady();
            return;
        }
    }

    const bool has_audio_media = std::any_of(
        media_refs.begin(), media_refs.end(), [](const auto& ref) {
            return ref.kind == "audio";
        });
#ifdef QAI_FORGE_LLAMACPP_MTMD
    const bool use_mtmd = !media_refs.empty() && sess.mtmd_ctx != nullptr;
#else
    const bool use_mtmd = false;
#endif
#ifdef QAI_FORGE_LLAMACPP_MTMD
    if (has_audio_media && !sess.mtmd_supports_audio) {
        sendError(event_id,
                  "Loaded llama.cpp worker does not support audio input.",
                  "unsupported_modality");
        sendReady();
        return;
    }
#else
    if (has_audio_media) {
        sendError(event_id,
                  "llama.cpp worker was built without MTMD audio support.",
                  "unsupported_modality");
        sendReady();
        return;
    }
#endif

    // ── Render messages/tools via the model's own chat template ───────────
    json messages_json = cmd.value("messages", json::array());
    std::vector<MediaRefView> marker_plan;
    std::string marker_error;
#ifdef QAI_FORGE_LLAMACPP_MTMD
    if (use_mtmd) {
        if (!buildMarkerPlan(
                messages_json, media_refs, mtmd_default_marker(), marker_plan, marker_error)) {
            sendError(event_id, marker_error, "invalid_request");
            sendReady();
            return;
        }
    } else if (!media_refs.empty()) {
        // This is the existing image-only llama.cpp behavior for a model
        // without a loaded projector: render the text and omit images. Audio
        // took the rejection path above and can never fall through here.
        LOG_WARN("[LlamaCppWorker] Received image(s) without an MMProj; "
                 "rendering the text-only prompt");
        if (!buildMarkerPlan(
                messages_json, media_refs, "", marker_plan, marker_error)) {
            sendError(event_id, marker_error, "invalid_request");
            sendReady();
            return;
        }
    }
#else
    if (!media_refs.empty()) {
        // Audio took the rejection path above. Preserve the old image-only
        // fallback for workers built without MTMD.
        LOG_WARN("[LlamaCppWorker] Received image(s) in a worker without MTMD; "
                 "rendering the text-only prompt");
        if (!buildMarkerPlan(
                messages_json, media_refs, "", marker_plan, marker_error)) {
            sendError(event_id, marker_error, "invalid_request");
            sendReady();
            return;
        }
    }
#endif

    std::string prompt;
    try {
        common_chat_templates_inputs inputs;
        inputs.use_jinja = true;
        inputs.add_generation_prompt = true;
        inputs.enable_thinking = cmd.value("enable_thinking", true);
        inputs.messages =
            common_chat_msgs_parse_oaicompat(common_json::parse(messages_json.dump()));

        json tools = cmd.value("tools", json::array());
        if (tools.is_array() && !tools.empty()) {
            inputs.tools = common_chat_tools_parse_oaicompat(common_json::parse(tools.dump()));
        }

        common_chat_params chat_params = common_chat_templates_apply(sess.chat_templates.get(), inputs);
        prompt = chat_params.prompt.str();
    } catch (const std::exception& e) {
        sendError(event_id, std::string("Failed to render chat template: ") + e.what());
        sendReady();
        return;
    }

    int n_ctx = (int)llama_n_ctx(sess.ctx);

    // ── Prefill: plain tokenize+decode, or mtmd tokenize+eval for images ───
    // `have_pending_batch` tracks whether a batch still needs llama_decode()
    // before the next sample — false right after an mtmd prefill, since
    // mtmd_helper_eval_chunks() already ran decode internally (logits_last).
    std::vector<llama_token> prompt_tokens;
    llama_batch pending_batch{};
    bool have_pending_batch = false;
    int prompt_positions = 0;
    int text_positions = 0;
    int image_positions = 0;
    int audio_positions = 0;

#ifdef QAI_FORGE_LLAMACPP_MTMD
    if (use_mtmd) {
        mtmd::bitmaps mtmd_bitmaps;
        mtmd::input_chunks mtmd_chunks(mtmd_input_chunks_init());
        for (const auto& view : marker_plan) {
            auto wrapper = mtmd_helper_bitmap_init_from_buf(
                sess.mtmd_ctx, view.data, view.len, /*placeholder=*/false,
                mtmd_helper_init_opt_default());
            if (!wrapper.bitmap) {
                sendError(event_id, "Failed to decode media item", "invalid_media");
                sendReady();
                return;
            }
            mtmd_bitmaps.entries.emplace_back(wrapper.bitmap);
        }

        mtmd_input_text input_text;
        input_text.text = prompt.c_str();
        input_text.text_len = prompt.size();
        input_text.add_special = true;
        input_text.parse_special = true;

        auto bitmap_ptrs = mtmd_bitmaps.c_ptr();
        int32_t tok_res = mtmd_tokenize(sess.mtmd_ctx, mtmd_chunks.ptr.get(),
                                        &input_text, bitmap_ptrs.data(), bitmap_ptrs.size());
        if (tok_res != 0) {
            sendError(event_id,
                      "mtmd_tokenize failed (code " + std::to_string(tok_res) + ")",
                      "invalid_media");
            sendReady();
            return;
        }

        const std::size_t chunk_count =
            mtmd_input_chunks_size(mtmd_chunks.ptr.get());
        for (std::size_t index = 0; index < chunk_count; ++index) {
            const mtmd_input_chunk* chunk =
                mtmd_input_chunks_get(mtmd_chunks.ptr.get(), index);
            const int positions = static_cast<int>(
                mtmd_input_chunk_get_n_pos(chunk));
            switch (mtmd_input_chunk_get_type(chunk)) {
                case MTMD_INPUT_CHUNK_TYPE_TEXT:
                    text_positions += positions;
                    break;
                case MTMD_INPUT_CHUNK_TYPE_IMAGE:
                    image_positions += positions;
                    break;
                case MTMD_INPUT_CHUNK_TYPE_AUDIO:
                    audio_positions += positions;
                    break;
                default:
                    break;
            }
        }
        prompt_positions = text_positions + image_positions + audio_positions;

        if (prompt_positions + std::max(0, max_tokens) > n_ctx) {
            sendError(event_id, "Prompt exceeds context size", "context_length_exceeded");
            sendReady();
            return;
        }

        llama_pos new_n_past = 0;
        int32_t eval_res = mtmd_helper_eval_chunks(
            sess.mtmd_ctx, sess.ctx, mtmd_chunks.ptr.get(),
            /*n_past=*/0, /*seq_id=*/0, /*n_batch=*/(int32_t)llama_n_batch(sess.ctx),
            /*logits_last=*/true, &new_n_past);
        if (eval_res != 0) {
            sendError(event_id, "mtmd_helper_eval_chunks failed (code " + std::to_string(eval_res) + ")");
            sendReady();
            return;
        }
        if ((int)new_n_past >= n_ctx) {
            sendError(event_id, "Prompt exceeds context size", "context_length_exceeded");
            sendReady();
            return;
        }
        // have_pending_batch stays false: logits for the first sample below
        // are already available from the eval above.
    } else
#endif
    {
        // ── Tokenize the rendered prompt ────────────────────────────────────
        int n_prompt_tokens = -llama_tokenize(sess.vocab, prompt.c_str(), (int32_t)prompt.size(),
                                               nullptr, 0, /*add_special=*/true, /*parse_special=*/true);
        if (n_prompt_tokens <= 0) {
            sendError(event_id, "Failed to count prompt tokens");
            sendReady();
            return;
        }
        prompt_tokens.resize(n_prompt_tokens);
        if (llama_tokenize(sess.vocab, prompt.c_str(), (int32_t)prompt.size(),
                            prompt_tokens.data(), (int32_t)prompt_tokens.size(),
                            /*add_special=*/true, /*parse_special=*/true) < 0) {
            sendError(event_id, "Failed to tokenize prompt");
            sendReady();
            return;
        }

        prompt_positions = static_cast<int>(prompt_tokens.size());
        text_positions = prompt_positions;
        if (prompt_positions + std::max(0, max_tokens) > n_ctx) {
            sendError(event_id, "Prompt exceeds context size", "context_length_exceeded");
            sendReady();
            return;
        }

        pending_batch = llama_batch_get_one(prompt_tokens.data(), (int32_t)prompt_tokens.size());
        have_pending_batch = true;
    }

    // ── Build the sampler chain for this request ───────────────────────────
    common_params_sampling sparams;
    sparams.top_k           = top_k > 0 ? top_k : 40;
    sparams.top_p           = top_p > 0.0f ? top_p : 1.0f;
    sparams.temp            = temperature;
    sparams.penalty_freq    = frequency_penalty;
    sparams.penalty_present = presence_penalty;
    sparams.penalty_repeat  = repetition_penalty;

    common_sampler* sampler = common_sampler_init(sess.model, sparams);
    if (!sampler) {
        sendError(event_id, "Failed to initialize sampler");
        sendReady();
        return;
    }

    std::string finish_reason = "stop";
    int n_generated = 0;
    OutputChannelFilterState output_channel_filter;
    std::string pending_utf8;

    // Raw (unfiltered) decoded text and a count of characters actually sent
    // to the client -- lets us detect the case where the model opens an
    // output channel block (e.g. "<|channel>thought") and never emits the
    // matching close marker before running out of budget, which otherwise
    // silently discards the entire generation (see fallback below).
    std::string raw_text_accum;
    size_t sent_chars = 0;

    while (true) {
        int n_ctx_used = (int)llama_memory_seq_pos_max(llama_get_memory(sess.ctx), 0) + 1;
        if (have_pending_batch) {
            if (n_ctx_used + pending_batch.n_tokens > n_ctx) {
                finish_reason = "length";
                break;
            }

            if (llama_decode(sess.ctx, pending_batch) != 0) {
                sendError(event_id, "llama_decode failed");
                common_sampler_free(sampler);
                sendReady();
                return;
            }
        } else if (n_ctx_used >= n_ctx) {
            finish_reason = "length";
            break;
        }

        llama_token new_token = common_sampler_sample(sampler, sess.ctx, -1);
        common_sampler_accept(sampler, new_token, /*is_generated=*/true);

        if (llama_vocab_is_eog(sess.vocab, new_token)) {
            finish_reason = "stop";
            break;
        }

        char piece_buf[256];
        int piece_len = llama_token_to_piece(sess.vocab, new_token, piece_buf, sizeof(piece_buf), 0, true);
        if (piece_len < 0) {
            sendError(event_id, "Failed to detokenize output");
            common_sampler_free(sampler);
            sendReady();
            return;
        }

        pending_utf8.append(piece_buf, piece_len);
        size_t safe_len = validateUtf8PrefixLen(pending_utf8);
        if (safe_len > 0) {
            raw_text_accum.append(pending_utf8, 0, safe_len);
            const std::string content = filterOutputChannelBlocks(
                pending_utf8.substr(0, safe_len), output_channel_filter);
            if (!content.empty()) {
                json token_msg = {
                    {"type", "TOKEN"},
                    {"event_id", event_id},
                    {"content", content}
                };
                sendMessage(token_msg);
                sent_chars += content.size();
            }
            pending_utf8.erase(0, safe_len);
        }

        ++n_generated;
        if (n_generated >= max_tokens) {
            finish_reason = "length";
            break;
        }

        pending_batch = llama_batch_get_one(&new_token, 1);
        have_pending_batch = true;
    }

    common_sampler_free(sampler);

    // Generation stopped with no further tokens to complete a pending
    // multi-byte sequence (shouldn't normally happen) — flush it anyway via
    // the hardened sendMessage() rather than silently dropping it.
    if (!pending_utf8.empty()) {
        raw_text_accum += pending_utf8;
        const std::string content =
            filterOutputChannelBlocks(pending_utf8, output_channel_filter);
        if (!content.empty()) {
            json token_msg = {
                {"type", "TOKEN"},
                {"event_id", event_id},
                {"content", content}
            };
            sendMessage(token_msg);
            sent_chars += content.size();
        }
        pending_utf8.clear();
    }

    std::string final_content = flushOutputChannelFilter(output_channel_filter);
    if (!final_content.empty()) {
        json token_msg = {
            {"type", "TOKEN"},
            {"event_id", event_id},
            {"content", final_content}
        };
        sendMessage(token_msg);
        sent_chars += final_content.size();
    }

    // The model opened an output channel block (e.g. a "<|channel>thought"
    // reasoning section) and never emitted the matching close marker before
    // generation ended -- normally this means every token is suppressed by
    // filterOutputChannelBlocks() and the client gets a fully empty
    // response despite consuming the whole token budget. Fall back to the
    // raw, unfiltered text so the client at least sees *something* instead
    // of silence.
    if (sent_chars == 0 && !raw_text_accum.empty()) {
        LOG_WARN("[LlamaCppWorker] output channel never closed ("
            << raw_text_accum.size()
            << " chars generated, 0 sent) -- falling back to raw text"
            << " event_id=" << event_id);
        json token_msg = {
            {"type", "TOKEN"},
            {"event_id", event_id},
            {"content", raw_text_accum}
        };
        sendMessage(token_msg);
    }

    json done_msg = {
        {"type", "DONE"},
        {"event_id", event_id},
        {"finish_reason", finish_reason},
        {"prompt_positions", prompt_positions},
        {"text_positions", text_positions},
        {"image_positions", image_positions},
        {"audio_positions", audio_positions},
        {"completion_tokens", n_generated}
    };
    sendMessage(done_msg);

    // Send READY to signal completion of this request
    sendReady("", sessionSupportsImage(sess), sessionSupportsAudio(sess));
}

// Scores each decision question in one forward pass per variant.

static qai_forge::llamacpp_decision::DecisionTypeInfo& ensureDecisionType(LlamaCppSession& sess) {
    if (!sess.decision_type) {
        sess.decision_type = std::make_unique<qai_forge::llamacpp_decision::DecisionTypeInfo>(
            qai_forge::llamacpp_decision::initDecisionType(sess.model, sess.vocab));
    }
    return *sess.decision_type;
}

static void handleDecision(LlamaCppSession& sess, const json& cmd) {
    using namespace qai_forge::llamacpp_decision;

    std::string event_id = cmd.value("event_id", "");

    if (!sess.loaded || !sess.ctx) {
        sendError(event_id, "Model not loaded");
        sendReady();
        return;
    }

    try {
        const DecisionTypeInfo& info = ensureDecisionType(sess);

        json decision = cmd.value("decision", json::object());
        std::vector<DecisionQuestionSpec> questions = parseDecisionQuestions(info, decision);
        json state = parseDecisionState(info, decision);

        std::vector<MediaRefView> media_refs;
        std::string media_error;
        const json media_refs_json = cmd.value("media_refs", json::array());
        if (!resolveMediaRefs(media_refs_json, g_image_shm_ptr,
                              g_image_shm_bytes, media_refs, media_error)) {
            throw std::invalid_argument(media_error);
        }
        validateDecisionMedia(info, decision, media_refs);

        DecisionExecContext exec;
        exec.ctx = sess.ctx;
        exec.model = sess.model;
        exec.vocab = sess.vocab;
#ifdef QAI_FORGE_LLAMACPP_MTMD
        exec.mtmd_ctx = sess.mtmd_ctx;
#endif

        long long input_tokens = 0;
        json decision_payload =
            executeDecisionRequest(exec, info, questions, state, decision,
                                   media_refs, input_tokens);

        json done_msg = {
            {"type", "DONE"},
            {"event_id", event_id},
            {"finish_reason", "stop"},
            {"prompt_positions", input_tokens},
            {"text_positions", input_tokens},
            {"image_positions", 0},
            {"audio_positions", 0},
            {"completion_tokens", 0},
            {"decision_payload", decision_payload.dump()}
        };
        sendMessage(done_msg);
    } catch (const DecisionNotImplemented& e) {
        sendError(event_id, e.what(), "not_implemented");
    } catch (const std::invalid_argument& e) {
        sendError(event_id, e.what(), "invalid_request");
    } catch (const std::exception& e) {
        sendError(event_id, e.what());
    }

    sendReady("", sessionSupportsImage(sess), sessionSupportsAudio(sess));
}

// ─────────────────────────────────────────────────────────────────────────────
// handleReset — clear the KV cache and send READY
// ─────────────────────────────────────────────────────────────────────────────

static void handleReset(LlamaCppSession& sess, const json& cmd) {
    std::string command_id = cmd.value("command_id", "");
    LOG_DEBUG("[LlamaCppWorker] RESET command_id=" << command_id);
    resetKvCache(sess);
    sendReady(command_id);
}

// ─────────────────────────────────────────────────────────────────────────────
// main — Worker entry point
// ─────────────────────────────────────────────────────────────────────────────

int main() {
    // Ignore SIGPIPE — parent may close socket at any time
    ::signal(SIGPIPE, SIG_IGN);

    // Install a SIGTERM handler so a signal arriving from ANY source (the
    // parent's own cleanupWorker() escalation after a SHUTDOWN IPC message
    // goes unacknowledged in time, a container runtime tearing down the
    // whole PID namespace, or an external supervisor/orchestration layer
    // killing this PID directly) sets g_shutdown_requested instead of
    // terminating the process immediately via SIGTERM's default
    // disposition. This lets the main loop fall through to the existing
    // cleanup block at the bottom of main() (mtmd_free/chat_templates.reset()
    // /llama_free/llama_model_free), which in turn lets ggml-hexagon's
    // backend-unregister path run its real (non-trivial) Hexagon DSP
    // session teardown — see InferenceWorkerManager::cleanupWorker()'s
    // comments for the full rationale. SIGINT is handled the same way for
    // interactive/debug use (e.g. Ctrl-C).
    ::signal(SIGTERM, handleTermSignal);
    ::signal(SIGINT, handleTermSignal);

    // llama.cpp's own logging (LLAMA_LOG_*/LOG_DBG macros) is independent of
    // QAIServe's LOG_LEVEL — it defaults to a threshold that hides the
    // per-backend buffer-size lines (load_tensors:, llama_kv_cache:,
    // sched_reserve:) equivalent to llama-server's `-lv 4`. This worker has
    // no CLI, so exposing that flag would otherwise require a rebuild.
    common_log_set_verbosity_thold(4);
    if (const char* verbosity_env = std::getenv("LLAMACPP_LOG_VERBOSITY")) {
        common_log_set_verbosity_thold(std::atoi(verbosity_env));
    }

    // Get socket FD from environment (set by InferenceWorkerManager::startWorker)
    const char* sock_fd_env = std::getenv("LLM_SOCKET_FD");
    if (!sock_fd_env) {
        LOG_ERROR("[LlamaCppWorker] LLM_SOCKET_FD not set");
        return 1;
    }
    g_sock_fd = std::atoi(sock_fd_env);
    if (g_sock_fd < 0) {
        LOG_ERROR("[LlamaCppWorker] Invalid socket FD: " << sock_fd_env);
        return 1;
    }

    // Attach the prompt shared-memory region inherited from the parent.
    // Unused by the structured EXECUTE path but always provided by the
    // base InferenceWorkerManager, so map it for protocol parity.
    const char* shm_fd_env    = std::getenv("PROMPT_SHM_FD");
    const char* shm_bytes_env = std::getenv("PROMPT_SHM_BYTES");
    if (shm_fd_env && shm_bytes_env) {
        int prompt_shm_fd = std::atoi(shm_fd_env);
        g_prompt_shm_bytes = std::strtoull(shm_bytes_env, nullptr, 10);
        void* mapped = mmap(nullptr, g_prompt_shm_bytes, PROT_READ, MAP_SHARED, prompt_shm_fd, 0);
        if (mapped != MAP_FAILED) {
            g_prompt_shm_ptr = static_cast<uint8_t*>(mapped);
        } else {
            LOG_WARN("[LlamaCppWorker] mmap of prompt shm region failed — continuing without it");
        }
    }

    // Attach the image shared-memory region inherited from the parent —
    // InferenceWorkerManager now creates this for process_type "llamacpp"
    // too (see Section H), used to resolve EXECUTE's "media_refs" for
    // image/audio requests against a model with an mmproj projector loaded.
    const char* image_shm_fd_env    = std::getenv("IMAGE_SHM_FD");
    const char* image_shm_bytes_env = std::getenv("IMAGE_SHM_BYTES");
    if (image_shm_fd_env && image_shm_bytes_env) {
        int image_shm_fd = std::atoi(image_shm_fd_env);
        g_image_shm_bytes = std::strtoull(image_shm_bytes_env, nullptr, 10);
        void* mapped = mmap(nullptr, g_image_shm_bytes, PROT_READ, MAP_SHARED, image_shm_fd, 0);
        if (mapped != MAP_FAILED) {
            g_image_shm_ptr = static_cast<uint8_t*>(mapped);
        } else {
            LOG_WARN("[LlamaCppWorker] mmap of image shm region failed — continuing without vision support");
        }
    }

    LOG_INFO("[LlamaCppWorker] Started, socket FD=" << g_sock_fd);

    // Step 1: Send initial READY (binary loaded, socket connected)
    sendReady();

    // Step 2: Wait for INIT command
    json init_cmd = readMessage();
    if (init_cmd.value("type", "") != "INIT") {
        LOG_ERROR("[LlamaCppWorker] Expected INIT, got: " << init_cmd.value("type", "?"));
        return 1;
    }

    std::string model_id    = init_cmd.value("model", "");
    std::string config_file = init_cmd.value("config_file", "");

    LOG_INFO("[LlamaCppWorker] INIT model=" << model_id << " config_file=" << config_file);

    std::string hexagon_devices;
    if (init_cmd.contains("llamacpp") && init_cmd["llamacpp"].contains("hexagon_devices")) {
        hexagon_devices = init_cmd["llamacpp"].value("hexagon_devices", "");
    }
    if (!hexagon_devices.empty()) {
        LOG_INFO("[LlamaCppWorker] Hexagon device selector: plan GGML_HEXAGON_DEVICES="
                 << hexagon_devices);
        setenv("GGML_HEXAGON_DEVICES", hexagon_devices.c_str(), 1);
    } else {
        LOG_INFO("[LlamaCppWorker] Hexagon device selector: none from plan — ggml-hexagon default applies");
    }



    // Step 3: Load model
    LlamaCppSession sess;
    if (!loadModel(sess, config_file)) {
        sendError("", "Failed to load model from config_file: " + config_file);
        return 1;
    }

    // Step 4: Send READY (model loaded, ready for inference)
    sendReady("", sessionSupportsImage(sess), sessionSupportsAudio(sess));

    LOG_INFO("[LlamaCppWorker] Ready for inference: model=" << model_id);

    // ── Main request loop ──────────────────────────────────────────────────
    while (true) {
        json cmd;
        try {
            cmd = readMessage();
        } catch (const ShutdownRequested&) {
            // SIGTERM/SIGINT observed while blocked in read() (EINTR) —
            // fall through to the same cleanup block used by an explicit
            // "SHUTDOWN" IPC command, rather than exiting abruptly. This is
            // what lets a signal delivered from outside the parent's own
            // IPC protocol (container runtime, external supervisor, etc.)
            // still allow ggml-hexagon's DSP session teardown to run.
            LOG_INFO("[LlamaCppWorker] Termination signal received — shutting down gracefully");
            break;
        } catch (const std::exception& e) {
            LOG_ERROR("[LlamaCppWorker] Read error: " << e.what());
            break;
        }

        // A termination signal may have arrived between readMessage() calls
        // (e.g. right after processing a command, before the next blocking
        // read begins) — check explicitly so it isn't missed.
        if (g_shutdown_requested) {
            LOG_INFO("[LlamaCppWorker] Termination signal received — shutting down gracefully");
            break;
        }

        std::string type = cmd.value("type", "");

        if (type == "EXECUTE") {
            handleExecute(sess, cmd);
        } else if (type == "DECISION") {
            handleDecision(sess, cmd);
        } else if (type == "RESET") {
            handleReset(sess, cmd);
        } else if (type == "SHUTDOWN") {
            LOG_INFO("[LlamaCppWorker] SHUTDOWN received — exiting");
            break;
        } else if (type == "SAVE_KV") {
            // KV save/restore not yet supported for llamacpp (MVP scope)
            std::string command_id = cmd.value("command_id", "");
            LOG_WARN("[LlamaCppWorker] SAVE_KV not supported — sending READY anyway");
            sendReady(command_id);
        } else if (type == "RESTORE_KV") {
            std::string command_id = cmd.value("command_id", "");
            LOG_WARN("[LlamaCppWorker] RESTORE_KV not supported — sending READY anyway");
            sendReady(command_id);
        } else {
            LOG_WARN("[LlamaCppWorker] Unknown command type: " << type);
        }
    }

    // Cleanup
#ifdef QAI_FORGE_LLAMACPP_MTMD
    if (sess.mtmd_ctx) {
        mtmd_free(sess.mtmd_ctx);
        sess.mtmd_ctx = nullptr;
    }
#endif
    sess.chat_templates.reset();
    if (sess.ctx) {
        llama_free(sess.ctx);
        sess.ctx = nullptr;
    }
    if (sess.model) {
        llama_model_free(sess.model);
        sess.model = nullptr;
    }

    LOG_INFO("[LlamaCppWorker] Exiting cleanly");
    return 0;
}
