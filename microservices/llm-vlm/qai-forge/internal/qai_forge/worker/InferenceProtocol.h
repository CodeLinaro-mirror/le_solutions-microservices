// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/worker/InferenceEvents.h"

#include <string>
#include <nlohmann/json.hpp>

using json = nlohmann::ordered_json;

// nlohmann::json's .value(key, default) only falls back to `default` when the
// key is absent — if the key is present but explicitly null, .value<std::string>()
// throws json::type_error.302. This inline helper treats an explicit null the
// same as an absent key. Defined here (not in an anonymous namespace, since
// this is a header) with an "ipc" prefix to avoid ODR / name-collision issues.
inline std::string ipcGetStringOrDefault(const json& obj,
                                          const std::string& key,
                                          const std::string& def = "") {
    if (!obj.is_object() || !obj.contains(key) || obj[key].is_null()) {
        return def;
    }
    const json& val = obj[key];
    return val.is_string() ? val.get<std::string>() : def;
}

// ─────────────────────────────────────────────────────────────────────────────
// InferenceProtocol — Layer 3 IPC Message Definitions
//
// Defines the JSON Lines protocol used between the Drogon server (Layer 3
// InferenceWorkerManager) and the genai-inference-worker subprocess.
//
// Design decisions:
//   - All messages are typed via the "type" field.
//   - Typed IPC event structs replace raw dictionary parsing.
//   - The protocol is identical to the Python implementation, ensuring
//     the C++ worker is a drop-in replacement for llm_process.py.
//
// Command flow:
//   Server → Worker: INIT, EXECUTE, RESET, SAVE_KV, RESTORE_KV, SHUTDOWN
//   Worker → Server: READY, TOKEN, DONE, ERROR
//
// EXECUTE carries the generative prompt inline as a JSON string. Generative
// prompts are normally small enough that an additional shared-memory region
// is unnecessary. VLM image tensors retain their separate shared-memory path.
// ─────────────────────────────────────────────────────────────────────────────

// ── Command types (Server → Worker) ──────────────────────────────────────────
namespace CommandType {
    constexpr const char* INIT          = "INIT";
    constexpr const char* EXECUTE       = "EXECUTE";
    constexpr const char* EMBED         = "EMBED";
    constexpr const char* RESET         = "RESET";
    constexpr const char* REINITIALIZE  = "REINITIALIZE";
    constexpr const char* SAVE_KV       = "SAVE_KV";
    constexpr const char* RESTORE_KV    = "RESTORE_KV";
    constexpr const char* ABORT         = "ABORT";
    constexpr const char* SHUTDOWN      = "SHUTDOWN";
    constexpr const char* CLEAR_SESSION = "CLEAR_SESSION";

    // Decision requests return DONE/ERROR, never streamed TOKEN events.
    constexpr const char* DECISION      = "DECISION";
}
// ── Response types (Worker → Server) ─────────────────────────────────────────
namespace ResponseType {
    constexpr const char* READY = "READY";
    constexpr const char* TOKEN = "TOKEN";
    constexpr const char* DONE  = "DONE";
    constexpr const char* ERROR = "ERROR";
}

// ─────────────────────────────────────────────────────────────────────────────
// Typed IPC Event Structs — DTOs at the IPC Boundary
//
// IPCReadyEvent/IPCTokenEvent/IPCDoneEvent/IPCErrorEvent now live in the
// public qai_forge/worker/InferenceEvents.h (included above) — they are part
// of the public qai_forge::IGenerativeBackend ABI's generate()/
// generateWithSession()/generateVlm() callback signatures. This header keeps
// only the wire-protocol machinery below, which is NOT part of the public
// backend ABI.
// ─────────────────────────────────────────────────────────────────────────────

// ─────────────────────────────────────────────────────────────────────────────
// InferenceProtocol — Serialization / Deserialization helpers
// ─────────────────────────────────────────────────────────────────────────────
class InferenceProtocol {
public:
    // ── Serialize a JSON message to a JSON Line (appends '\n') ────────────────
    static std::string serialize(const json& msg) {
        return msg.dump() + "\n";
    }

    // ── Deserialize a JSON Line to a json object ──────────────────────────────
    static json deserialize(const std::string& line) {
        return json::parse(line);
    }

    // ── Command factory methods ───────────────────────────────────────────────

    static json createEmbeddingCommand(const std::string& event_id,
                                       const std::string& model,
                                       const json& inputs) {
        return {{"type", CommandType::EMBED}, {"event_id", event_id},
                {"model", model}, {"inputs", inputs}};
    }

    static json createInitCommand(const std::string& model_id,
                                   const std::string& config_file,
                                   const std::string& sampler_config,
                                   int max_slots,
                                   bool streaming = true,
                                   bool kv_reuse = false) {
        return {
            {"type", CommandType::INIT},
            {"model", model_id},
            {"config_file", config_file},
            {"sampler_config", sampler_config},
            {"streaming", streaming},
            {"max_slots", max_slots},
            {"kv_reuse", kv_reuse}
        };
    }

    // session_id: continuous-batching slot key. Empty ("") means single-slot
    // mode — the worker's legacy singular engine. Non-empty routes to (or
    // lazily creates) that session's own LlmEngine/dialog slot.
    static json createLlmExecuteCommand(const std::string& event_id,
                                         const std::string& prompt,
                                         bool streaming,
                                      int max_tokens = 1024,
                                      float temperature = 1.0f,
                                      float top_p = 1.0f,
                                      int top_k = 40,
                                      float presence_penalty = 0.0f,
                                      float frequency_penalty = 0.0f,
                                      bool bypass_think_filter = false,
                                      const std::string& session_id = "",
                                      bool kv_invalidated = false) {
        json cmd = {
            {"type", CommandType::EXECUTE},
            {"event_id", event_id},
            {"session_id", session_id},
            {"prompt", prompt},
            {"streaming", streaming},
            {"max_tokens", max_tokens},
            {"temperature", temperature},
            {"top_p", top_p},
            {"top_k", top_k},
            {"presence_penalty", presence_penalty},
            {"frequency_penalty", frequency_penalty},
            {"bypass_think_filter", bypass_think_filter}
        };
        if (!session_id.empty()) {
            cmd["session_id"] = session_id;
        }
        if (kv_invalidated) {
            cmd["kv_invalidated"] = true;
        }
        return cmd;
    }

    static json createExecuteCommand(const std::string& event_id,
                                      const json& prompt_ref,
                                      bool streaming,
                                      int max_tokens = 1024,
                                      float temperature = 1.0f,
                                      float top_p = 1.0f,
                                      int top_k = 40,
                                      float presence_penalty = 0.0f,
                                      float frequency_penalty = 0.0f,
                                      bool bypass_think_filter = false,
                                      const std::string& session_id = "") {
        auto cmd = createLlmExecuteCommand(event_id, prompt_ref.dump(), streaming, max_tokens, temperature, top_p, top_k, presence_penalty, frequency_penalty, bypass_think_filter, session_id);
        cmd.erase("prompt");
        cmd["prompt_ref"] = prompt_ref;
        return cmd;
    }

    static json createStructuredExecuteCommand(
        const std::string& event_id,
        const json& messages,
        const json& tools,
        bool streaming,
        int max_tokens = 1024,
        float temperature = 1.0f,
        float top_p = 1.0f,
        int top_k = 40,
        float presence_penalty = 0.0f,
        float frequency_penalty = 0.0f,
        float repetition_penalty = 1.1f,
        const std::string& session_id = "",
        bool enable_thinking = true) {
        return {
            {"type", CommandType::EXECUTE},
            {"event_id", event_id},
            {"session_id", session_id},
            {"messages", messages},
            {"tools", tools},
            {"streaming", streaming},
            {"max_tokens", max_tokens},
            {"temperature", temperature},
            {"top_p", top_p},
            {"top_k", top_k},
            {"presence_penalty", presence_penalty},
            {"frequency_penalty", frequency_penalty},
            {"repetition_penalty", repetition_penalty},
            {"enable_thinking", enable_thinking}
        };
    }

    static json createResetCommand(const std::string& command_id = "",
                                    const std::string& session_id = "") {
        json cmd = {{"type", CommandType::RESET}, {"session_id", session_id}};
        if (!command_id.empty()) cmd["command_id"] = command_id;
        return cmd;
    }

    static json createReinitializeCommand(const std::string& command_id,
                                           const std::string& session_id) {
        return {{"type", CommandType::REINITIALIZE},
                {"command_id", command_id},
                {"session_id", session_id}};
    }

    static json createSaveKvCommand(const std::string& checkpoint_name,
                                     const std::string& command_id = "",
                                     const std::string& session_id = "") {
        json cmd = {
            {"type", CommandType::SAVE_KV},
            {"checkpoint_name", checkpoint_name},
            {"session_id", session_id}
        };
        if (!command_id.empty()) cmd["command_id"] = command_id;
        return cmd;
    }

    static json createRestoreKvCommand(const std::string& checkpoint_name,
                                        const std::string& command_id = "",
                                        const std::string& session_id = "") {
        json cmd = {
            {"type", CommandType::RESTORE_KV},
            {"checkpoint_name", checkpoint_name},
            {"session_id", session_id}
        };
        if (!command_id.empty()) cmd["command_id"] = command_id;
        return cmd;
    }

    // Session-scoped cancellation. The worker signals GENIE_DIALOG_ACTION_ABORT
    // on that session's dialog handle only — other concurrent sessions'
    // generations are unaffected. Used in place of killing the whole worker
    // process when a single request is cancelled under continuous batching.
    static json createAbortCommand(const std::string& session_id,
                                    const std::string& command_id = "") {
        json cmd = {{"type", CommandType::ABORT}, {"session_id", session_id}};
        if (!command_id.empty()) cmd["command_id"] = command_id;
        return cmd;
    }

    static json createShutdownCommand() {
        return {{"type", CommandType::SHUTDOWN}};
    }

    static json createClearSessionCommand(const std::string& session_id,
                                           const std::string& command_id = "") {
        json cmd = {
            {"type",       CommandType::CLEAR_SESSION},
            {"session_id", session_id}
        };
        if (!command_id.empty()) cmd["command_id"] = command_id;
        return cmd;
    }

    // Sends the prebuilt payload; the worker returns DONE or ERROR, not TOKEN.
    static json createDecisionCommand(const std::string& event_id,
                                       const json& decision,
                                       const std::string& session_id = "") {
        return {
            {"type", CommandType::DECISION},
            {"event_id", event_id},
            {"session_id", session_id},
            {"decision", decision}
        };
    }

    // ── Response parsers ──────────────────────────────────────────────────────

    static IPCReadyEvent parseReady(const json& msg) {
        return {
            msg.value("command_id", ""),
            msg.value("event_id", "")
        };
    }

    static IPCTokenEvent parseToken(const json& msg) {
        return {
            ipcGetStringOrDefault(msg, "event_id", ""),
            ipcGetStringOrDefault(msg, "session_id", ""),
            ipcGetStringOrDefault(msg, "content", "")
        };
    }

    static IPCDoneEvent parseDone(const json& msg) {
        return {
            msg.value("event_id", ""),
            msg.value("session_id", ""),
            msg.value("finish_reason", "stop"),
            msg.value("prompt_positions", 0),
            msg.value("text_positions", 0),
            msg.value("image_positions", 0),
            msg.value("audio_positions", 0),
            msg.value("completion_tokens", 0),
            msg.value("n_ctx_used", 0),
            msg.value("n_ctx_seq", 0),
            msg.value("n_reused", 0),
            msg.value("decision_payload", "")
        };
    }

    static IPCErrorEvent parseError(const json& msg) {
        return {
            msg.value("event_id", ""),
            msg.value("session_id", ""),
            msg.value("command_id", ""),
            msg.value("message", "Unknown error"),
            msg.value("code", "")
        };
    }
};
