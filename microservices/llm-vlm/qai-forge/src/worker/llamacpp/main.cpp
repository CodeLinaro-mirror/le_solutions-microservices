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
#include <chrono>
#include <stdexcept>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <csignal>
#include <atomic>
#include <exception>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <thread>
#include <algorithm>
#include <iterator>
#include <memory>
#include <unordered_set>
#include <utility>
#include <deque>

// POSIX
#include <unistd.h>
#include <poll.h>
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
#include "common/fit.h"

#include "KvSlots.h"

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

// Receive buffer shared by readMessage() and pumpSocket(). Commands read
// while a request is generating (see generationAbortRequested()) wait in
// g_deferred_cmds until the main loop picks them up.
static std::string g_read_buf;
static std::deque<json> g_deferred_cmds;
static bool g_peer_closed = false;

static json readMessage() {
    std::string& read_buf = g_read_buf;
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
                      bool supports_audio = false,
                      const json& memory = json()) {
    json msg = {{"type", "READY"}};
    if (!command_id.empty()) msg["command_id"] = command_id;
    msg["supports_image"] = supports_image;
    msg["supports_audio"] = supports_audio;
    // Optional: real footprint (buildMemoryReport) for replica admission.
    if (memory.is_object() && !memory.empty()) msg["memory"] = memory;
    sendMessage(msg);
}

static void sendError(const std::string& event_id,
                      const std::string& message,
                      const std::string& code = "",
                      bool retryable = true) {
    json msg = {
        {"type", "ERROR"},
        {"event_id", event_id},
        {"message", message}
    };
    if (!code.empty()) msg["code"] = code;
    // false: deterministic failure (e.g. over the NPU session budget).
    if (!retryable) msg["retryable"] = false;
    sendMessage(msg);
}

// Moves any bytes already waiting on the socket into g_deferred_cmds without
// blocking. Sets g_peer_closed on EOF or error.
static void pumpSocket() {
    struct pollfd pfd;
    pfd.fd = g_sock_fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    while (!g_peer_closed && ::poll(&pfd, 1, 0) > 0) {
        if (!(pfd.revents & POLLIN)) {
            g_peer_closed = true;  // POLLHUP / POLLERR without data
            break;
        }
        char chunk[4096];
        const ssize_t n = ::read(g_sock_fd, chunk, sizeof(chunk));
        if (n > 0) {
            g_read_buf.append(chunk, static_cast<size_t>(n));
        } else if (n == 0 || errno != EINTR) {
            g_peer_closed = true;
            break;
        }
        pfd.revents = 0;
    }

    size_t newline_pos;
    while ((newline_pos = g_read_buf.find('\n')) != std::string::npos) {
        const std::string line = g_read_buf.substr(0, newline_pos);
        g_read_buf.erase(0, newline_pos + 1);
        try {
            g_deferred_cmds.push_back(json::parse(line));
        } catch (const std::exception& e) {
            LOG_WARN("[LlamaCppWorker] Dropping malformed command while generating: " << e.what());
        }
    }
}

// Tokens per llama_decode call during prefill (GENAI_LLAMACPP_PREFILL_CHUNK,
// default 512, 0 = whole prompt). ABORT/shutdown is polled between chunks.
static size_t prefillChunkTokens() {
    static const size_t value = [] {
        const char* env = std::getenv("GENAI_LLAMACPP_PREFILL_CHUNK");
        if (!env || env[0] == '\0') return static_cast<size_t>(512);
        char* end = nullptr;
        const long parsed = std::strtol(env, &end, 10);
        if (end == env || *end != '\0' || parsed < 0) return static_cast<size_t>(512);
        return static_cast<size_t>(parsed);
    }();
    return value;
}

// Called once per decode step. Returns true when the running generation
// should stop: an ABORT for this session (or with no session), a pending
// SHUTDOWN, a termination signal, or a closed socket. Every ABORT seen is
// acked with READY on its command_id; other commands stay queued.
static bool generationAbortRequested(const std::string& session_id) {
    if (g_shutdown_requested) return true;
    pumpSocket();
    bool stop = g_peer_closed;
    for (auto it = g_deferred_cmds.begin(); it != g_deferred_cmds.end();) {
        const std::string type = it->value("type", "");
        if (type == "ABORT") {
            std::string target;
            if (it->contains("session_id") && (*it)["session_id"].is_string()) {
                target = (*it)["session_id"].get<std::string>();
            }
            if (target.empty() || target == session_id) {
                stop = true;
            }
            const std::string command_id = it->value("command_id", "");
            it = g_deferred_cmds.erase(it);
            sendReady(command_id);
        } else {
            if (type == "SHUTDOWN") stop = true;
            ++it;
        }
    }
    return stop;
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

    // Per-session KV reuse (sidecar "kv_sessions", 0 = off). When off, every
    // request starts from a clean context on sequence 0, as before.
    bool kv_reuse = false;
    int  n_seq_max = 1;
    std::string kv_cache_type = "f16"; // effective K/V cache type: "f16" or "q8_0"
    int  kv_checkpoints = 4;           // checkpoints kept per slot
    // GENAI_SESSION_IDLE_TIMEOUT_SECONDS: a session slot idle this long is
    // released (tokens, checkpoints, sequence KV). 0 disables.
    std::chrono::seconds kv_session_idle_ttl{600};
    // GENAI_LLAMACPP_KV_CHECKPOINT_MAX_MB: cap on host memory held by
    // checkpoints across all slots. 0 disables.
    size_t kv_checkpoint_max_bytes = 1024ull * 1024 * 1024;
    bool kv_use_checkpoints = false;   // memory cannot drop a partial range
    int  n_swa = 0;
    llamacpp_kv::SlotTable slots;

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
    // Decision (non-causal) model: llama_decode needs n_ubatch >= prompt tokens,
    // so the context uses n_ubatch = n_batch and ignores GENAI_LLAMACPP_N_UBATCH.
    bool decision_model = false;
    // Why loadModel() refused, when it is something the caller can act on
    // (reported to the client in the load error instead of a generic message).
    std::string load_error;

    // Initialized on first use; failures are retried rather than cached.
    std::unique_ptr<qai_forge::llamacpp_decision::DecisionTypeInfo> decision_type;
};

// Memory held after load (weights, KV, compute per device/host) from llama.cpp's
// own breakdown, plus the mmproj file size, which the breakdown omits.
// Empty object if the breakdown is unavailable.

static json buildMemoryReport(const LlamaCppSession& sess) {
    constexpr size_t kMiB = 1024ull * 1024ull;
    const auto to_mb = [kMiB](size_t bytes) -> long {
        return static_cast<long>((bytes + kMiB - 1) / kMiB);
    };

    json report = json::object();
    if (!sess.ctx) return report;

    try {
        size_t model_bytes = 0, context_bytes = 0, compute_bytes = 0;
        json rows = json::array();
        for (const auto& row : common_memory_breakdown_rows(sess.ctx)) {
            model_bytes   += row.model;
            context_bytes += row.context;
            compute_bytes += row.compute;
            if (row.model + row.context + row.compute == 0) continue;
            const char* kind =
                row.kind == common_memory_breakdown_row::DEVICE ? "device" :
                row.kind == common_memory_breakdown_row::HOST   ? "host"   : "buffer_type";
            rows.push_back({
                {"name", row.name},
                {"kind", kind},
                {"model_mb", to_mb(row.model)},
                {"kv_mb", to_mb(row.context)},
                {"compute_mb", to_mb(row.compute)},
            });
        }

        size_t mmproj_bytes = 0;
#ifdef QAI_FORGE_LLAMACPP_MTMD
        if (sess.mtmd_ctx && !sess.mmproj_path.empty()) {
            std::error_code ec;
            const auto size = std::filesystem::file_size(sess.mmproj_path, ec);
            if (!ec) mmproj_bytes = static_cast<size_t>(size);
        }
#endif

        report = {
            {"model_mb", to_mb(model_bytes)},
            {"kv_mb", to_mb(context_bytes)},
            {"compute_mb", to_mb(compute_bytes)},
            {"mmproj_mb", to_mb(mmproj_bytes)},
            {"total_mb", to_mb(model_bytes + context_bytes + compute_bytes + mmproj_bytes)},
            {"n_ctx", static_cast<long>(llama_n_ctx(sess.ctx))},
            {"n_seq_max", sess.n_seq_max},
            {"kv_type", sess.kv_cache_type},
            {"n_gpu_layers", sess.n_gpu_layers},
            {"rows", std::move(rows)},
        };
    } catch (const std::exception& e) {
        LOG_WARN("[LlamaCppWorker] Memory report unavailable: " << e.what());
        return json::object();
    }
    return report;
}

// Refuse a load that one NPU session cannot map. A failed fastrpc mapping aborts
// the worker during the first decode and leaves DSP-side buffers allocated until
// reboot, so the per-session total (weights + KV + compute, plus host-buffer
// weights when GGML_HEXAGON_HOSTBUF is on) is checked right after the context
// exists and the load fails cleanly instead.

// Per-session budget in MiB (GENAI_HEXAGON_SESSION_LIMIT_MB, 0 = off). The 1900
// default is measured on IQ9 (Hexagon v73) only: 1780 MiB mapped, 2170 MiB
// crashed. Calibrate per board; llama.cpp's own VA limit is higher than what
// fastrpc actually allows.
static long hexagonSessionLimitMb() {
    constexpr long kDefaultLimitMb = 1900;
    if (const char* env = std::getenv("GENAI_HEXAGON_SESSION_LIMIT_MB"); env && env[0] != '\0') {
        char* end = nullptr;
        const long value = std::strtol(env, &end, 10);
        if (end == env || *end != '\0' || value < 0) {
            LOG_WARN("[LlamaCppWorker] GENAI_HEXAGON_SESSION_LIMIT_MB='" << env
                     << "' is not a non-negative integer; using " << kDefaultLimitMb);
            return kDefaultLimitMb;
        }
        return value;
    }
    return kDefaultLimitMb;
}

struct HexagonBudgetVerdict {
    bool ok = true;
    std::string error;  // first offending session, ready to show to the caller
};

// Compares each NPU session's weights + KV + compute (from llama.cpp's own
// memory breakdown) with the budget. Works on a real context and on a
// no_alloc probe alike. Rows without a Hexagon device give an ok verdict.
static HexagonBudgetVerdict evaluateHexagonBudget(
        const std::vector<common_memory_breakdown_row>& rows, long limit_mb, bool log_sessions) {
    constexpr size_t kMiB = 1024ull * 1024ull;
    HexagonBudgetVerdict verdict;
    if (limit_mb == 0) return verdict;  // check disabled

    const char* hostbuf_env = std::getenv("GGML_HEXAGON_HOSTBUF");
    const bool hostbuf = !(hostbuf_env && hostbuf_env[0] != '\0' && std::atoi(hostbuf_env) == 0);

    struct SessionUse { std::string name; size_t model = 0, kv = 0, compute = 0; };
    std::vector<SessionUse> sessions;
    size_t host_model = 0;
    for (const auto& row : rows) {
        if (row.kind == common_memory_breakdown_row::DEVICE && row.name.rfind("HTP", 0) == 0) {
            sessions.push_back({row.name, row.model, row.context, row.compute});
        } else if (row.kind == common_memory_breakdown_row::HOST) {
            host_model = row.model;
        }
    }
    if (sessions.empty()) return verdict;  // no Hexagon device in use

    // CPU-assigned weights live in a host buffer mapped through the first session.
    if (hostbuf) sessions.front().model += host_model;

    const size_t limit_bytes = static_cast<size_t>(limit_mb) * kMiB;
    for (const auto& s : sessions) {
        const size_t total = s.model + s.kv + s.compute;
        if (log_sessions) {
            LOG_INFO("[LlamaCppWorker] Hexagon session " << s.name << ": " << (total / kMiB)
                     << " MiB mapped (weights " << (s.model / kMiB) << ", KV " << (s.kv / kMiB)
                     << ", compute " << (s.compute / kMiB) << "), budget " << limit_mb << " MiB"
                     << (std::getenv("GENAI_HEXAGON_SESSION_LIMIT_MB") ? " (configured)"
                                                                        : " (default, measured on IQ9/v73 only)"));
        }
        if (total <= limit_bytes) continue;
        verdict.ok = false;
        if (verdict.error.empty()) {
            verdict.error =
                "NPU session " + s.name + " would map " + std::to_string(total / kMiB) +
                " MiB (weights " + std::to_string(s.model / kMiB) + ", KV " +
                std::to_string(s.kv / kMiB) + ", compute " + std::to_string(s.compute / kMiB) +
                "), over the " + std::to_string(limit_mb) +
                " MiB per-session budget. Lower GENAI_LLAMACPP_NGL (or set it to auto), set "
                "GENAI_LLAMACPP_N_UBATCH (e.g. 128) or GGML_HEXAGON_HOSTBUF=0, or use a "
                "smaller quantization.";
        }
    }
    return verdict;
}

static bool checkHexagonSessionBudget(LlamaCppSession& sess) {
    const long limit_mb = hexagonSessionLimitMb();
    if (limit_mb == 0 || !sess.ctx) return true;  // check disabled

    try {
        const HexagonBudgetVerdict verdict =
            evaluateHexagonBudget(common_memory_breakdown_rows(sess.ctx), limit_mb, true);
        if (!verdict.ok) {
            if (sess.load_error.empty()) sess.load_error = verdict.error;
            LOG_ERROR("[LlamaCppWorker] " << verdict.error << " Loading it would make the NPU "
                      "mapping fail and abort the worker. Raise GENAI_HEXAGON_SESSION_LIMIT_MB "
                      "only if this configuration is known to work (0 disables the check).");
        }
        return verdict.ok;
    } catch (const std::exception& e) {
        LOG_WARN("[LlamaCppWorker] Hexagon session budget check skipped: " << e.what());
        return true;
    }
}

// Context parameters shared by the real context and the auto-NGL probes, so a
// probe measures what the load will allocate.

static int workerThreadCount() {
    // All cores: GGML_DEFAULT_N_THREADS (4) leaves some idle.
    const unsigned int hw_threads = std::thread::hardware_concurrency();
    return hw_threads > 0 ? static_cast<int>(hw_threads) : 4;
}

// GENAI_LLAMACPP_KV_QUANT=on|1|true requests a q8_0 KV cache (~47% smaller than
// f16). It needs flash attention and head size % 32; if context creation fails
// the caller falls back to f16. Anything else keeps f16.
static bool kvQuantRequestedFromEnv(bool log) {
    const char* env = std::getenv("GENAI_LLAMACPP_KV_QUANT");
    if (!env || env[0] == '\0') return false;
    const std::string value(env);
    const bool on = value == "on" || value == "1" || value == "true";
    if (log && !on && value != "off" && value != "0" && value != "false") {
        LOG_WARN("[LlamaCppWorker] GENAI_LLAMACPP_KV_QUANT='" << value
                 << "' is not on/off; using the f16 KV cache");
    }
    return on;
}

static llama_context_params makeContextParams(
        const LlamaCppSession& sess, int n_seq, bool quantized_kv, bool log) {
    llama_context_params p = llama_context_default_params();
    // context_size is the per-sequence capacity; the context holds n_seq_max
    // sequences. n_batch covers one full prompt.
    p.n_ctx     = sess.context_size * n_seq;
    p.n_seq_max = n_seq;
    p.n_batch   = sess.context_size;
    p.n_threads       = workerThreadCount();
    p.n_threads_batch = p.n_threads;

    // GENAI_LLAMACPP_N_UBATCH (default 512): compute buffers scale with it, so a
    // smaller value shrinks the NPU memory a session maps, at some prefill cost.
    // Not for decision models: non-causal attention decodes the whole prompt in
    // one ubatch (llama-context.cpp asserts n_ubatch >= n_tokens, aborting the worker).
    if (sess.decision_model) {
        p.n_ubatch = p.n_batch;
    } else if (const char* env = std::getenv("GENAI_LLAMACPP_N_UBATCH"); env && env[0] != '\0') {
        char* end = nullptr;
        const long value = std::strtol(env, &end, 10);
        if (end == env || *end != '\0' || value < 1) {
            if (log) {
                LOG_WARN("[LlamaCppWorker] GENAI_LLAMACPP_N_UBATCH='" << env
                         << "' is not a positive integer; keeping the default");
            }
        } else {
            p.n_ubatch = static_cast<uint32_t>(std::min<long>(value, sess.context_size));
            if (log) {
                LOG_INFO("[LlamaCppWorker] n_ubatch=" << p.n_ubatch << " (GENAI_LLAMACPP_N_UBATCH)");
            }
        }
    }
    if (quantized_kv) {
        p.type_k = GGML_TYPE_Q8_0;
        p.type_v = GGML_TYPE_Q8_0;
    }
    return p;
}

// GENAI_LLAMACPP_NGL=auto: the largest n_gpu_layers whose NPU sessions all fit the
// budget. Probes use no_alloc (metadata only, nothing mapped): first all layers,
// then a binary search over [0, n_layer] (NPU memory grows with layer count).
// Returns n_gpu_layers (999 = all), or -1 if probing failed; the caller then
// keeps its configured value and the post-load budget check still applies.

static int chooseAutoGpuLayers(const LlamaCppSession& sess, const llama_model_params& base_params) {
    const long limit_mb = hexagonSessionLimitMb();
    if (limit_mb == 0) {
        LOG_WARN("[LlamaCppWorker] NGL=auto needs the session budget "
                 "(GENAI_HEXAGON_SESSION_LIMIT_MB=0 disables it); offloading everything");
        return -1;
    }

    const auto started = std::chrono::steady_clock::now();
    const bool want_quant = kvQuantRequestedFromEnv(false);
    int probes = 0;
    int n_layer = 0;

    try {
        const auto fits = [&](int ngl) -> bool {
            ++probes;
            llama_model_params mp = base_params;
            mp.n_gpu_layers = ngl;
            mp.no_alloc  = true;
            mp.load_mode = LLAMA_LOAD_MODE_NONE;
            llama_model* model = llama_model_load_from_file(sess.model_path.c_str(), mp);
            if (!model) throw std::runtime_error("model metadata could not be loaded");
            n_layer = llama_model_n_layer(model);

            // Same q8_0 -> f16 fallback as the real load.
            llama_context* ctx = nullptr;
            if (want_quant) {
                ctx = llama_init_from_model(
                    model, makeContextParams(sess, sess.n_seq_max, true, false));
            }
            if (!ctx) {
                ctx = llama_init_from_model(
                    model, makeContextParams(sess, sess.n_seq_max, false, false));
            }
            std::vector<common_memory_breakdown_row> rows;
            const bool measured = ctx != nullptr;
            if (ctx) {
                rows = common_memory_breakdown_rows(ctx);
                llama_free(ctx);
            }
            llama_model_free(model);
            if (!measured) throw std::runtime_error("context could not be sized");
            return evaluateHexagonBudget(rows, limit_mb, false).ok;
        };

        int chosen = 999;  // everything
        if (!fits(chosen)) {
            int lo = 0, hi = n_layer;  // 0 (CPU only) always fits; n_layer+1 just failed
            while (lo < hi) {
                const int mid = (lo + hi + 1) / 2;
                if (fits(mid)) lo = mid; else hi = mid - 1;
            }
            chosen = lo;
        }
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started).count();
        LOG_INFO("[LlamaCppWorker] Auto NGL: n_gpu_layers="
                 << (chosen == 999 ? std::string("all") : std::to_string(chosen))
                 << " of " << (n_layer + 1) << " (" << probes << " probe(s), " << ms << " ms)");
        return chosen;
    } catch (const std::exception& e) {
        LOG_WARN("[LlamaCppWorker] Auto NGL probe failed after " << probes << " probe(s): "
                 << e.what() << "; offloading everything (the budget check still applies)");
        return -1;
    }
}

// ggml-hexagon never deletes its registry, so session teardown never runs and
// each worker leaks ~17 MB of DSP buffers until reboot. The llama.cpp build is
// patched (build-llamacpp-hexagon.sh) to export a release hook; call it once,
// after the last llama object is freed. No-op if the hook is absent.

static void releaseHexagonSessions() {
    ggml_backend_reg_t reg = ggml_backend_reg_by_name("HTP");
    if (!reg) return;
    using release_fn = void (*)(ggml_backend_reg_t);
    const auto release = reinterpret_cast<release_fn>(
        ggml_backend_reg_get_proc_address(reg, "ggml_backend_hexagon_release"));
    if (!release) {
        LOG_DEBUG("[LlamaCppWorker] Hexagon release hook not available in this llama.cpp build");
        return;
    }
    LOG_INFO("[LlamaCppWorker] Releasing Hexagon sessions");
    release(reg);
}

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

// Best-effort session release on an abnormal death (uncaught exception, abort).
// SIGKILL cannot be caught and still leaks. Runs once, under an 8 s alarm so a
// broken session cannot keep the process alive.
static std::atomic<bool> g_crash_release_started{false};

static void releaseOnCrash(const char* why) {
    if (g_crash_release_started.exchange(true)) return;
    ::alarm(8);  // SIGALRM's default action ends the process if the release hangs
    LOG_ERROR("[LlamaCppWorker] Abnormal exit (" << why << "): releasing Hexagon sessions");
    releaseHexagonSessions();
}

static void crashSignalHandler(int sig) {
    releaseOnCrash(sig == SIGSEGV ? "SIGSEGV" : "SIGABRT");
    ::signal(sig, SIG_DFL);
    ::raise(sig);
}

static void installCrashRelease() {
    std::set_terminate([] {
        releaseOnCrash("uncaught exception");
        std::abort();
    });
    ::signal(SIGABRT, crashSignalHandler);
    ::signal(SIGSEGV, crashSignalHandler);
}

// Batch with explicit sequence and positions (llama_batch_get_one is fixed to
// sequence 0). Only the last token requests logits.
struct SeqBatch {
    std::vector<llama_token>   tokens;
    std::vector<llama_pos>     pos;
    std::vector<int32_t>       n_seq_id;
    std::vector<llama_seq_id>  seq_ids;
    std::vector<llama_seq_id*> seq_id_ptrs;
    std::vector<int8_t>        logits;
    llama_batch                batch{};

    void set(const llama_token* data, size_t count, llama_pos start, llama_seq_id seq) {
        tokens.assign(data, data + count);
        pos.resize(count);
        n_seq_id.assign(count, 1);
        seq_ids.assign(count, seq);
        seq_id_ptrs.resize(count);
        logits.assign(count, 0);
        for (size_t i = 0; i < count; ++i) {
            pos[i] = start + static_cast<llama_pos>(i);
            seq_id_ptrs[i] = &seq_ids[i];
        }
        if (count > 0) logits[count - 1] = 1;
        batch = llama_batch{};
        batch.n_tokens = static_cast<int32_t>(count);
        batch.token    = tokens.data();
        batch.pos      = pos.data();
        batch.n_seq_id = n_seq_id.data();
        batch.seq_id   = seq_id_ptrs.data();
        batch.logits   = logits.data();
    }
};

// Drops a session's cached KV unless the request completed. An early return
// after the KV was touched would otherwise leave cached tokens that no longer
// match it.
struct KvGuard {
    LlamaCppSession& sess;
    size_t           slot;
    llama_seq_id     seq;
    bool             committed = false;

    ~KvGuard() {
        if (sess.kv_reuse && !committed && sess.ctx) {
            sess.slots.at(slot).resetCache();
            llama_memory_seq_rm(llama_get_memory(sess.ctx), seq, -1, -1);
        }
    }
};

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
    sess.decision_model = cfg.value("decision_model", false);
    // NGL=auto: measured by chooseAutoGpuLayers; n_gpu_layers is the fallback.
    const bool ngl_auto = cfg.value("n_gpu_layers_auto", false);
    sess.clip_npu        = cfg.value("clip_npu", false);
    sess.flash_attn_type = cfg.value("flash_attn_type", std::string("disabled"));
    const int kv_sessions = std::clamp(cfg.value("kv_sessions", 0), 0, 16);
    sess.kv_reuse = kv_sessions > 0;
    sess.n_seq_max = std::max(kv_sessions, 1);
    sess.kv_checkpoints = 4;  // fixed: not a user-facing setting
    {
        auto read_env_long = [](const char* name, long fallback) {
            const char* env = std::getenv(name);
            if (!env || env[0] == '\0') return fallback;
            char* end = nullptr;
            const long parsed = std::strtol(env, &end, 10);
            if (end == env || *end != '\0' || parsed < 0) {
                LOG_WARN("[LlamaCppWorker] " << name << "='" << env
                         << "' is not a non-negative integer; using " << fallback);
                return fallback;
            }
            return parsed;
        };
        sess.kv_session_idle_ttl = std::chrono::seconds(
            read_env_long("GENAI_SESSION_IDLE_TIMEOUT_SECONDS", 600));
        sess.kv_checkpoint_max_bytes = static_cast<size_t>(
            read_env_long("GENAI_LLAMACPP_KV_CHECKPOINT_MAX_MB", 1024)) * 1024 * 1024;
    }
    sess.slots = llamacpp_kv::SlotTable(static_cast<size_t>(sess.n_seq_max));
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

    // GENAI_LLAMACPP_KV_OVERRIDES (forwarded in the sidecar): llama.cpp --override-kv
    // syntax, e.g. "lfm2moe.expert_used_count=int:3". The array must outlive the model
    // load (the auto-NGL probes use it too) and end with an empty key.
    std::vector<llama_model_kv_override> kv_overrides;
    {
        const std::string kv_text = cfg.value("kv_overrides", std::string());
        size_t start = 0;
        while (start <= kv_text.size() && !kv_text.empty()) {
            size_t end = kv_text.find(',', start);
            if (end == std::string::npos) end = kv_text.size();
            const std::string item = kv_text.substr(start, end - start);
            if (!item.empty() && !string_parse_kv_override(item.c_str(), kv_overrides)) {
                sess.load_error = "invalid GENAI_LLAMACPP_KV_OVERRIDES entry '" + item +
                                  "' (expected KEY=TYPE:VALUE, TYPE is int|float|bool|str)";
                LOG_ERROR("[LlamaCppWorker] " << sess.load_error);
                return false;
            }
            start = end + 1;
        }
    }
    if (!kv_overrides.empty()) {
        LOG_INFO("[LlamaCppWorker] KV overrides applied: " << cfg.value("kv_overrides", std::string()));
        kv_overrides.emplace_back();
        kv_overrides.back().key[0] = 0;
        model_params.kv_overrides = kv_overrides.data();
    }

    if (ngl_auto) {
        const int chosen = chooseAutoGpuLayers(sess, model_params);
        if (chosen >= 0) {
            sess.n_gpu_layers = chosen;
            model_params.n_gpu_layers = chosen;
        }
    }

    sess.model = llama_model_load_from_file(sess.model_path.c_str(), model_params);
    if (!sess.model) {
        LOG_ERROR("[LlamaCppWorker] Failed to load model: " << sess.model_path);
        return false;
    }

    sess.vocab = llama_model_get_vocab(sess.model);

    const int n_threads = workerThreadCount();

    llama_context_params ctx_params = makeContextParams(sess, sess.n_seq_max, false, true);
    const bool kv_quant_requested = kvQuantRequestedFromEnv(true);

    const auto create_context = [&](int n_seq, bool quantized) -> llama_context* {
        return llama_init_from_model(
            sess.model, makeContextParams(sess, n_seq, quantized, false));
    };

    // KV is allocated up front for context_size x n_seq_max, so a large
    // n_seq_max can fail context creation (null context). At each size try q8_0
    // (if requested) then f16, then halve n_seq_max rather than fail the load.
    // The context size is never reduced silently.
    const int requested_n_seq_max = sess.n_seq_max;
    bool kv_quant_active = false;
    int n_seq = sess.n_seq_max;
    while (true) {
        if (kv_quant_requested) {
            sess.ctx = create_context(n_seq, /*quantized=*/true);
            if (sess.ctx) {
                kv_quant_active = true;
                break;
            }
        }
        sess.ctx = create_context(n_seq, /*quantized=*/false);
        if (sess.ctx || n_seq <= 1) {
            break;
        }
        const int reduced = std::max(1, n_seq / 2);
        LOG_WARN("[LlamaCppWorker] Context creation failed with n_seq_max=" << n_seq
                 << "; retrying with n_seq_max=" << reduced);
        n_seq = reduced;
    }
    if (n_seq != sess.n_seq_max) {
        sess.n_seq_max = n_seq;
        sess.slots = llamacpp_kv::SlotTable(static_cast<size_t>(n_seq));
    }
    ctx_params.n_ctx     = sess.context_size * sess.n_seq_max;
    ctx_params.n_seq_max = sess.n_seq_max;
    if (sess.ctx) {
        sess.kv_cache_type = kv_quant_active ? "q8_0" : "f16";
        if (kv_quant_requested && !kv_quant_active) {
            LOG_WARN("[LlamaCppWorker] q8_0 KV cache requested but not usable for this "
                     "model/backend (needs flash attention and a head size divisible by 32, "
                     "and enough memory); using f16");
        }
        if (sess.n_seq_max < requested_n_seq_max) {
            LOG_WARN("[LlamaCppWorker] KV reuse capacity reduced: sessions " << requested_n_seq_max
                     << " -> " << sess.n_seq_max << " (the larger KV cache did not fit)");
        }
        LOG_INFO("[LlamaCppWorker] KV cache: type=" << sess.kv_cache_type
                 << " quant_requested=" << (kv_quant_requested ? "on" : "off")
                 << " n_ctx=" << ctx_params.n_ctx << " n_seq_max=" << sess.n_seq_max);
    }
    if (!sess.ctx) {
        LOG_ERROR("[LlamaCppWorker] Failed to create context for: " << sess.model_path
                  << " (context_size=" << sess.context_size << " n_seq_max=" << sess.n_seq_max
                  << "). The KV cache did not fit; lower GENAI_CONTEXT_CAPPING or the model's "
                     "context size. See the preceding llama.cpp / ggml-hex errors for the limit hit.");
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

    // Pick the KV strategy from what the memory supports (not from the model
    // name): partial sequence removal -> prefix reuse; otherwise checkpoints
    // of the part of the state that cannot be rolled back.
    if (sess.kv_reuse) {
        sess.n_swa = llama_model_n_swa(sess.model);
        const common_context_seq_rm_type rm = common_context_can_seq_rm(sess.ctx);
        if (rm == COMMON_CONTEXT_SEQ_RM_TYPE_NO) {
            sess.kv_reuse = false;
            LOG_WARN("[LlamaCppWorker] KV reuse requested but the context has no sequence "
                     "memory; disabled");
        } else {
            sess.kv_use_checkpoints = rm == COMMON_CONTEXT_SEQ_RM_TYPE_FULL ||
                                      rm == COMMON_CONTEXT_SEQ_RM_TYPE_RS ||
                                      sess.n_swa > 0;
            LOG_INFO("[LlamaCppWorker] KV reuse on: sessions=" << sess.n_seq_max
                     << " strategy=" << (sess.kv_use_checkpoints ? "checkpoint" : "prefix")
                     << " seq_rm_type=" << static_cast<int>(rm)
                     << " n_swa=" << sess.n_swa
                     << " checkpoints=" << sess.kv_checkpoints);
        }
    }

    if (!checkHexagonSessionBudget(sess)) {
        // Free here, while the worker is healthy, so the NPU buffers are released.
#ifdef QAI_FORGE_LLAMACPP_MTMD
        if (sess.mtmd_ctx) {
            mtmd_free(sess.mtmd_ctx);
            sess.mtmd_ctx = nullptr;
        }
#endif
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

// Saves the part of the sequence state that cannot be rolled back (recurrent
// or SWA memory) as a checkpoint covering the first n_tokens tokens.
static void saveKvCheckpoint(LlamaCppSession& sess, size_t slot_index,
                             llama_seq_id seq, size_t n_tokens) {
    const size_t size = llama_state_seq_get_size_ext(
        sess.ctx, seq, LLAMA_STATE_SEQ_FLAGS_PARTIAL_ONLY);
    if (size == 0) {
        LOG_DEBUG("[LlamaCppWorker] KV checkpoint skipped: empty partial state");
        return;
    }
    llamacpp_kv::Checkpoint ckpt;
    ckpt.n_tokens = static_cast<int64_t>(n_tokens);
    ckpt.data.resize(size);
    const size_t written = llama_state_seq_get_data_ext(
        sess.ctx, ckpt.data.data(), size, seq, LLAMA_STATE_SEQ_FLAGS_PARTIAL_ONLY);
    if (written != size) {
        LOG_WARN("[LlamaCppWorker] KV checkpoint skipped: size mismatch "
                 << written << "/" << size);
        return;
    }
    sess.slots.at(slot_index).addCheckpoint(
        std::move(ckpt), static_cast<size_t>(sess.kv_checkpoints));
    sess.slots.trimCheckpointBytes(sess.kv_checkpoint_max_bytes, slot_index);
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

    std::string session_id;
    if (cmd.contains("session_id") && cmd["session_id"].is_string()) {
        session_id = cmd["session_id"].get<std::string>();
    }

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
#ifdef QAI_FORGE_LLAMACPP_COMMON_JSON_API
        inputs.messages = common_chat_msgs_parse_oaicompat(
            common_json::parse(messages_json.dump()));
#else
        inputs.messages = common_chat_msgs_parse_oaicompat(messages_json);
#endif

        json tools = cmd.value("tools", json::array());
        if (tools.is_array() && !tools.empty()) {
#ifdef QAI_FORGE_LLAMACPP_COMMON_JSON_API
            inputs.tools = common_chat_tools_parse_oaicompat(
                common_json::parse(tools.dump()));
#else
            inputs.tools = common_chat_tools_parse_oaicompat(tools);
#endif
        }

        common_chat_params chat_params = common_chat_templates_apply(sess.chat_templates.get(), inputs);
#ifdef QAI_FORGE_LLAMACPP_COMMON_JSON_API
        prompt = chat_params.prompt.str();
#else
        prompt = chat_params.prompt;
#endif
    } catch (const std::exception& e) {
        sendError(event_id, std::string("Failed to render chat template: ") + e.what());
        sendReady();
        return;
    }

    // Per-sequence capacity (equals the context size when reuse is off).
    int n_ctx = (int)llama_n_ctx_seq(sess.ctx);

    // Sequence for this request. With KV reuse each session owns a sequence
    // and keeps its KV between turns; otherwise the context is cleared and
    // sequence 0 is used, as before.
    llama_seq_id seq = 0;
    size_t slot_index = 0;
    if (sess.kv_reuse) {
        bool evicted = false;
        slot_index = sess.slots.acquire(session_id, &evicted);
        seq = static_cast<llama_seq_id>(slot_index);
        if (evicted) {
            LOG_INFO("[LlamaCppWorker] KV slot " << slot_index << " taken over by session='"
                     << session_id << "' (least recently used)");
        }
    } else {
        resetKvCache(sess);
    }
    KvGuard kv_guard{sess, slot_index, seq};

    // ── Prefill: plain tokenize+decode, or mtmd tokenize+eval for images ───
    // `have_pending_batch` tracks whether a batch still needs llama_decode()
    // before the next sample — false right after an mtmd prefill, since
    // mtmd_helper_eval_chunks() already ran decode internally (logits_last).
    std::vector<llama_token> prompt_tokens;
    std::vector<llama_token> generated_tokens;
    SeqBatch prompt_batch;
    SeqBatch step_batch;
    size_t n_reused = 0;
    const char* kv_strategy = sess.kv_reuse ? "clear" : "off";
    llama_batch pending_batch{};
    bool have_pending_batch = false;
    // ABORT/shutdown seen between prefill chunks (the abort is consumed there).
    bool prefill_aborted = false;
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
                sess.mtmd_ctx, view.data, view.len, /*placeholder=*/false
#ifdef QAI_FORGE_LLAMACPP_COMMON_JSON_API
                , mtmd_helper_init_opt_default()
#endif
            );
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

        // Media chunks cannot be verified token by token: start this session's
        // sequence from scratch and leave its cached tokens empty.
        if (sess.kv_reuse) {
            llama_memory_seq_rm(llama_get_memory(sess.ctx), seq, -1, -1);
            sess.slots.at(slot_index).resetCache();
            LOG_INFO("[LlamaCppWorker] KV: session='" << session_id << "' seq=" << seq
                     << " strategy=clear reused=0/" << prompt_positions
                     << " fallback='media request'");
        }

        llama_pos new_n_past = 0;
        int32_t eval_res = mtmd_helper_eval_chunks(
            sess.mtmd_ctx, sess.ctx, mtmd_chunks.ptr.get(),
            /*n_past=*/0, /*seq_id=*/seq, /*n_batch=*/(int32_t)llama_n_batch(sess.ctx),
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

        // Choose how much of this session's resident KV can be kept. The
        // strategy follows what the memory supports, probed from the actual
        // operations: continue as is, drop the tail (partial seq_rm), restore
        // a checkpoint, or clear. Any failure falls back to a full clear.
        size_t reuse = 0;
        std::string kv_fallback;
        if (sess.kv_reuse) {
            auto& slot = sess.slots.at(slot_index);
            auto* mem = llama_get_memory(sess.ctx);
            slot.dropCheckpointsAfter(llamacpp_kv::commonPrefix(slot.tokens, prompt_tokens));
            reuse = llamacpp_kv::reusablePrefix(slot.tokens, prompt_tokens);
            kv_strategy = "clear";
            bool kept = false;
            if (reuse > 0) {
                if (reuse == slot.tokens.size()) {
                    // The resident KV already holds exactly this prefix.
                    if (static_cast<size_t>(llama_memory_seq_pos_max(mem, seq) + 1) == reuse) {
                        kv_strategy = "prefix";
                        kept = true;
                    } else {
                        kv_fallback = "resident length mismatch";
                    }
                } else if (!sess.kv_use_checkpoints) {
                    if (llama_memory_seq_rm(mem, seq, static_cast<llama_pos>(reuse), -1)) {
                        kv_strategy = "prefix";
                        kept = true;
                    } else {
                        kv_fallback = "partial seq_rm failed";
                    }
                }
                if (!kept) {
                    const llamacpp_kv::Checkpoint* ck = slot.findCheckpoint(reuse);
                    if (ck == nullptr) {
                        if (kv_fallback.empty()) kv_fallback = "no checkpoint";
                    } else {
                        const size_t ck_tokens = static_cast<size_t>(ck->n_tokens);
                        const size_t n_read = llama_state_seq_set_data_ext(
                            sess.ctx, ck->data.data(), ck->data.size(), seq,
                            LLAMA_STATE_SEQ_FLAGS_PARTIAL_ONLY);
                        if (n_read == ck->data.size() &&
                            llama_memory_seq_rm(mem, seq, static_cast<llama_pos>(ck_tokens), -1)) {
                            reuse = ck_tokens;
                            kv_strategy = "checkpoint";
                            kept = true;
                        } else {
                            kv_fallback = "checkpoint restore failed";
                            slot.checkpoints.clear();
                        }
                    }
                }
            }
            if (!kept) {
                llama_memory_seq_rm(mem, seq, -1, -1);
                reuse = 0;
                slot.tokens.clear();
            }
            LOG_INFO("[LlamaCppWorker] KV: session='" << session_id << "' seq=" << seq
                     << " strategy=" << kv_strategy
                     << " reused=" << reuse << "/" << prompt_tokens.size()
                     << " fallback='" << kv_fallback << "'");
        }
        n_reused = reuse;

        // Prefill the tail here so a checkpoint can be taken at the prompt end,
        // in chunks so ABORT/shutdown is seen within one chunk.
        const size_t tail_tokens = prompt_tokens.size() - reuse;
        const size_t chunk_tokens = prefillChunkTokens() > 0 ? prefillChunkTokens() : tail_tokens;
        for (size_t off = 0; off < tail_tokens; off += chunk_tokens) {
            if (off > 0 && generationAbortRequested(session_id)) {
                prefill_aborted = true;
                break;
            }
            const size_t n = std::min(chunk_tokens, tail_tokens - off);
            prompt_batch.set(prompt_tokens.data() + reuse + off, n,
                             static_cast<llama_pos>(reuse + off), seq);
            if (llama_decode(sess.ctx, prompt_batch.batch) != 0) {
                sendError(event_id, "llama_decode failed");
                sendReady();
                return;
            }
        }
        if (!prefill_aborted && sess.kv_reuse && sess.kv_use_checkpoints) {
            saveKvCheckpoint(sess, slot_index, seq, prompt_tokens.size());
        }
        // have_pending_batch stays false: logits for the first sample below
        // come from the prefill above.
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
        if (prefill_aborted || generationAbortRequested(session_id)) {
            finish_reason = "abort";
            break;
        }
        int n_ctx_used = (int)llama_memory_seq_pos_max(llama_get_memory(sess.ctx), seq) + 1;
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
        generated_tokens.push_back(new_token);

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

        // Next position = tokens already in this sequence's KV.
        const llama_pos next_pos =
            llama_memory_seq_pos_max(llama_get_memory(sess.ctx), seq) + 1;
        step_batch.set(&new_token, 1, next_pos, seq);
        pending_batch = step_batch.batch;
        have_pending_batch = true;
    }

    common_sampler_free(sampler);

    // Record which tokens are now in this session's KV so the next turn can
    // reuse the matching prefix. Media requests leave the cache empty. The
    // last sampled token may not have been decoded, so trim to the real length.
    if (sess.kv_reuse) {
        auto& slot = sess.slots.at(slot_index);
        if (use_mtmd) {
            slot.resetCache();
        } else {
            const llama_pos kv_len =
                llama_memory_seq_pos_max(llama_get_memory(sess.ctx), seq) + 1;
            std::vector<llama_token> resident = prompt_tokens;
            resident.insert(resident.end(), generated_tokens.begin(), generated_tokens.end());
            resident.resize(std::min(resident.size(),
                                     static_cast<size_t>(std::max<llama_pos>(kv_len, 0))));
            slot.dropCheckpointsAfter(resident.size());
            slot.tokens = std::move(resident);
        }
    }
    kv_guard.committed = true;
    if (sess.kv_reuse) {
        // Idle time counts from the end of the turn, not from its start.
        sess.slots.touch(slot_index);
    }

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
        {"completion_tokens", n_generated},
        {"n_ctx_used", (int)llama_memory_seq_pos_max(llama_get_memory(sess.ctx), seq) + 1},
        {"n_ctx_seq", (int)llama_n_ctx_seq(sess.ctx)},
        {"n_reused", (int)n_reused},
        {"kv_strategy", kv_strategy}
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

    // The decision pass clears the whole context and decodes on sequence 0,
    // which destroys every session's cached KV. Forget the slots so the next
    // EXECUTE starts from an honest, empty state instead of trusting tokens
    // that are no longer resident.
    if (sess.kv_reuse) {
        sess.slots.releaseAll();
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
    std::string session_id;
    if (cmd.contains("session_id") && cmd["session_id"].is_string()) {
        session_id = cmd["session_id"].get<std::string>();
    }
    if (sess.kv_reuse && !session_id.empty() && sess.ctx) {
        // Free only this session's sequence; other sessions keep their KV.
        if (const auto slot = sess.slots.release(session_id)) {
            llama_memory_seq_rm(llama_get_memory(sess.ctx),
                                static_cast<llama_seq_id>(*slot), -1, -1);
        }
    } else {
        sess.slots.releaseAll();
        resetKvCache(sess);
    }
    sendReady(command_id);
}

// ─────────────────────────────────────────────────────────────────────────────
// Idle session release — safety net for sessions that are never deleted.
// A slot idle for kv_session_idle_ttl gives up its tokens, checkpoints and
// sequence KV. The model weights stay loaded.
// ─────────────────────────────────────────────────────────────────────────────

static void releaseIdleSessions(LlamaCppSession& sess) {
    if (!sess.kv_reuse || !sess.ctx || sess.kv_session_idle_ttl.count() <= 0) return;
    const auto released = sess.slots.releaseIdle(
        std::chrono::steady_clock::now(), sess.kv_session_idle_ttl);
    for (const auto& [slot, session_id] : released) {
        llama_memory_seq_rm(llama_get_memory(sess.ctx),
                            static_cast<llama_seq_id>(slot), -1, -1);
        LOG_INFO("[LlamaCppWorker] KV slot " << slot << " released: session='"
                 << session_id << "' idle for " << sess.kv_session_idle_ttl.count() << "s");
    }
}

// Blocks until a command is readable, releasing idle sessions on each timeout
// of the wait. Without KV reuse or a TTL it returns at once and the caller
// blocks in readMessage() as before.
static void waitForCommand(LlamaCppSession& sess) {
    if (!sess.kv_reuse || sess.kv_session_idle_ttl.count() <= 0) return;
    const auto interval = std::min(std::chrono::seconds(30),
                                   std::max(std::chrono::seconds(1),
                                            sess.kv_session_idle_ttl / 4));
    while (g_read_buf.find('\n') == std::string::npos) {
        if (g_shutdown_requested) throw ShutdownRequested{};
        struct pollfd pfd;
        pfd.fd = g_sock_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        const int ready = ::poll(&pfd, 1, static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(interval).count()));
        if (ready > 0) return;  // data, hangup or error: readMessage() sorts it out
        if (ready == 0) releaseIdleSessions(sess);
        // ready < 0 (EINTR): loop and re-check the shutdown flag.
    }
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
    installCrashRelease();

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
        // A budget rejection (load_error set) is deterministic: no retry.
        sendError("", "Failed to load model from config_file: " + config_file +
                      (sess.load_error.empty() ? std::string() : " — " + sess.load_error),
                  /*code=*/"", /*retryable=*/sess.load_error.empty());
        releaseHexagonSessions();
        return 1;
    }

    // Step 4: Send READY with the memory footprint.
    const json memory_report = buildMemoryReport(sess);
    if (!memory_report.empty()) {
        LOG_INFO("[LlamaCppWorker] Memory: total=" << memory_report.value("total_mb", 0L)
                 << "MiB model=" << memory_report.value("model_mb", 0L)
                 << "MiB kv=" << memory_report.value("kv_mb", 0L)
                 << "MiB compute=" << memory_report.value("compute_mb", 0L)
                 << "MiB mmproj=" << memory_report.value("mmproj_mb", 0L)
                 << "MiB kv_type=" << memory_report.value("kv_type", std::string("f16"))
                 << " ngl=" << memory_report.value("n_gpu_layers", 0)
                 << " n_ctx=" << memory_report.value("n_ctx", 0L)
                 << " n_seq_max=" << memory_report.value("n_seq_max", 0));
    }
    sendReady("", sessionSupportsImage(sess), sessionSupportsAudio(sess), memory_report);

    LOG_INFO("[LlamaCppWorker] Ready for inference: model=" << model_id);

    // ── Main request loop ──────────────────────────────────────────────────
    while (true) {
        json cmd;
        try {
            // Commands that arrived while a request was generating come first.
            if (!g_deferred_cmds.empty()) {
                cmd = std::move(g_deferred_cmds.front());
                g_deferred_cmds.pop_front();
            } else {
                waitForCommand(sess);
                cmd = readMessage();
            }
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
        } else if (type == "ABORT") {
            // Nothing is generating: ack so the parent does not time out and
            // escalate to killing the worker.
            sendReady(cmd.value("command_id", ""));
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

    releaseHexagonSessions();
    LOG_INFO("[LlamaCppWorker] Exiting cleanly");
    return 0;
}
