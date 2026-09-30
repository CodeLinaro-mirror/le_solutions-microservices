// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include "qai_forge/InternalDTOs.h"
#include <string>
#include <vector>
#include <optional>

// ─────────────────────────────────────────────────────────────────────────────
// ReasoningRouter — Layer 2 Stream Processor
//
// Sits between the InferenceWorkerManager token stream and Layer 1.
// Routes raw token fragments to the correct DTO field:
//   - Inside <think>...</think>  → StreamChunk(reasoning_content=token)
//   - Outside thinking block     → StreamChunk(content_delta=token)
//
// Correctly handles partial tags at stream boundaries (e.g., one chunk ends
// with "<thi", next starts with "nk>") via an internal carry buffer.
//
// Used when bypass_think_filter=true (reasoning models like DeepSeek-R1, Qwen3).
// When bypass_think_filter=false, this router is not used — tokens go directly
// to content_delta.
// ─────────────────────────────────────────────────────────────────────────────

enum class ChannelState {
    OUTSIDE,    // Currently in the answer channel
    INSIDE,     // Currently inside a <think>...</think> block
    DISCARDING  // Discarding over-budget thinking until the end tag
};

enum class BudgetState {
    IDLE,      // Not yet activated
    COUNTING,  // Counting thinking tokens
    FORCING,   // Budget exhausted; discard thinking until end tag
    DONE       // Natural end of thinking block
};

// ─────────────────────────────────────────────────────────────────────────────
// ReasoningBudgetTracker — enforces max thinking token budget
// ─────────────────────────────────────────────────────────────────────────────
class ReasoningBudgetTracker {
public:
    /**
     * @param budget_tokens  Max thinking tokens. -1 = unlimited,
     *                       0 = suppress immediately.
     */
    explicit ReasoningBudgetTracker(int budget_tokens);

    void activate();
    void deactivate();
    BudgetState accept(const std::string& text_fragment);

    /**
     * Accepts only the prefix that fits the remaining budget.
     *
     * @return Number of bytes from text_fragment that may be emitted.
     */
    int acceptWithinBudget(const std::string& text_fragment);

    bool isExhausted() const { return state_ == BudgetState::FORCING; }
    int tokensCounted() const { return counted_; }
    BudgetState state() const { return state_; }

private:
    static int estimateTokens(const std::string& text_fragment);

    // Walks `byte_offset` backward past any UTF-8 continuation bytes so a
    // truncation point computed from a raw token/byte estimate never splits
    // a multi-byte character in half.
    static int clampToUtf8Boundary(const std::string& text, int byte_offset);

    int budget_;
    int remaining_;
    int counted_ = 0;
    BudgetState state_ = BudgetState::IDLE;
};

// ─────────────────────────────────────────────────────────────────────────────
// ReasoningRouter — routes raw token stream to typed StreamChunk DTOs
// ─────────────────────────────────────────────────────────────────────────────
class ReasoningRouter {
public:
    /**
     * @param session_id     Used to populate StreamChunk.id
     * @param model_id       Used to populate StreamChunk.model
     * @param start_tag      e.g. "<think>"
     * @param end_tag        e.g. "</think>"
     * @param budget_tokens  Max thinking tokens (-1 = unlimited)
     */
    ReasoningRouter(const std::string& session_id,
                    const std::string& model_id,
                    const std::string& start_tag = "<think>",
                    const std::string& end_tag = "</think>",
                    int budget_tokens = -1);

    /**
     * Process a raw token fragment from the inference worker.
     * Appends zero or more StreamChunk DTOs to `out` (does NOT clear `out`
     * first — callers streaming per-token should clear/reuse a single
     * caller-owned vector across calls to avoid a fresh heap allocation
     * every token; the vector is typically empty or holds 0-1 elements per
     * call, so returning by value here would allocate on virtually every
     * invocation during a streamed reasoning response).
     *
     * Handles partial tag buffering: if a fragment ends mid-tag (e.g. "<thi"),
     * the partial tag is held in the carry buffer until the next fragment arrives.
     */
    void route(const std::string& token_fragment, std::vector<StreamChunk>& out);

    /**
     * Returns true if the router is currently inside a thinking block.
     */
    bool isInsideThinking() const {
        return state_ == ChannelState::INSIDE ||
               state_ == ChannelState::DISCARDING;
    }

    /**
     * Force the router out of the thinking channel.
     */
    void forceOutside() { state_ = ChannelState::OUTSIDE; }

    /**
     * Returns the accumulated full thinking content (for non-streaming responses).
     */
    const std::string& getThinkingContent() const { return full_thinking_; }

    /**
     * Returns the accumulated full answer content (for non-streaming responses).
     */
    const std::string& getAnswerContent() const { return full_answer_; }

    /**
     * Returns the number of thinking token fragments counted.
     */
    int getThinkingTokenCount() const { return budget_tracker_.tokensCounted(); }

private:
    std::string session_id_;
    std::string model_id_;
    std::string start_tag_;
    std::string end_tag_;

    ChannelState state_ = ChannelState::OUTSIDE;
    std::string carry_buffer_;

    ReasoningBudgetTracker budget_tracker_;
    bool budget_forced_ = false;

    std::string full_thinking_;
    std::string full_answer_;

    // Find the longest suffix of `data` that is a prefix of `tag`
    static std::optional<std::string> findPartialPrefix(const std::string& data,
                                                          const std::string& tag);

    // Emit a thinking-channel chunk, enforcing the budget tracker.
    // Appends zero or more StreamChunks to `results`.
    void emitThinkingChunk(const std::string& text, std::vector<StreamChunk>& results);

    // Discard over-budget thinking content until the matching end tag is seen.
    void discardThinkingUntilEndTag();
};
