// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

// -----------------------------------------------------------------------------
// KvSlots - per-session KV bookkeeping for the llama.cpp worker.
//
// Each slot is one llama.cpp sequence. It records the tokens whose KV is
// resident (token i at position i), so the next request can reuse the longest
// matching prefix and decode only the rest. Matching is on tokens, so a stale
// or evicted slot can only shorten the reused prefix, never corrupt output.
//
// A slot may also hold checkpoints: saved copies of the sequence state taken
// at known token counts. They serve models whose memory cannot drop a partial
// range (recurrent or hybrid memory): the newest checkpoint inside the common
// prefix is restored and only the tail is decoded.
//
// No llama.cpp dependency: tokens are int32_t (llama_token), so this header
// can be tested without a model.
// -----------------------------------------------------------------------------

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace llamacpp_kv {

using Token = int32_t;

inline size_t commonPrefix(const std::vector<Token>& a, const std::vector<Token>& b) {
    const size_t limit = std::min(a.size(), b.size());
    size_t n = 0;
    while (n < limit && a[n] == b[n]) ++n;
    return n;
}

// Leading tokens of `prompt` that can be taken from `cached`. At least one
// prompt token is always left to decode, because sampling needs its logits.
inline size_t reusablePrefix(const std::vector<Token>& cached,
                             const std::vector<Token>& prompt) {
    if (prompt.empty()) return 0;
    return std::min(commonPrefix(cached, prompt), prompt.size() - 1);
}

struct Checkpoint {
    int64_t n_tokens = 0;          // tokens covered by this state (positions [0, n_tokens))
    std::vector<uint8_t> data;     // llama_state_seq_get_data_ext() blob
};

struct Slot {
    bool in_use = false;
    std::string session_id;
    std::vector<Token> tokens;           // tokens whose KV is resident
    std::vector<Checkpoint> checkpoints; // insertion order, oldest first
    uint64_t last_used = 0;

    // Forget everything cached for this slot.
    void resetCache() {
        tokens.clear();
        checkpoints.clear();
    }

    // Checkpoint with the largest n_tokens that is > 0 and <= max_tokens.
    const Checkpoint* findCheckpoint(size_t max_tokens) const {
        const Checkpoint* best = nullptr;
        for (const auto& c : checkpoints) {
            if (c.n_tokens <= 0 || static_cast<size_t>(c.n_tokens) > max_tokens) continue;
            if (!best || c.n_tokens > best->n_tokens) best = &c;
        }
        return best;
    }

    // Erase checkpoints that cover more than `n_tokens` tokens: they describe
    // tokens that are no longer a prefix of the stream.
    void dropCheckpointsAfter(size_t n_tokens) {
        checkpoints.erase(
            std::remove_if(checkpoints.begin(), checkpoints.end(),
                           [n_tokens](const Checkpoint& c) {
                               return c.n_tokens > static_cast<int64_t>(n_tokens);
                           }),
            checkpoints.end());
    }

    // Add a checkpoint. A checkpoint with the same n_tokens is replaced; if
    // the ring is full the oldest one is dropped. max_count == 0 stores none.
    void addCheckpoint(Checkpoint c, size_t max_count) {
        if (max_count == 0) return;
        checkpoints.erase(
            std::remove_if(checkpoints.begin(), checkpoints.end(),
                           [&c](const Checkpoint& x) { return x.n_tokens == c.n_tokens; }),
            checkpoints.end());
        while (checkpoints.size() >= max_count) {
            checkpoints.erase(checkpoints.begin());
        }
        checkpoints.push_back(std::move(c));
    }
};

class SlotTable {
public:
    explicit SlotTable(size_t count = 1) : slots_(std::max<size_t>(count, 1)) {}

    size_t size() const { return slots_.size(); }
    Slot& at(size_t index) { return slots_[index]; }

    std::optional<size_t> find(const std::string& session_id) const {
        for (size_t i = 0; i < slots_.size(); ++i) {
            if (slots_[i].in_use && slots_[i].session_id == session_id) return i;
        }
        return std::nullopt;
    }

    // Slot for `session_id`: its existing slot, else a free one, else the
    // least recently used (`evicted` is then set; the caller must clear that
    // sequence's KV). A newly assigned slot starts with nothing cached.
    size_t acquire(const std::string& session_id, bool* evicted = nullptr) {
        if (evicted) *evicted = false;
        ++clock_;
        if (const auto existing = find(session_id)) {
            slots_[*existing].last_used = clock_;
            return *existing;
        }
        size_t pick = slots_.size();
        for (size_t i = 0; i < slots_.size(); ++i) {
            if (!slots_[i].in_use) { pick = i; break; }
        }
        if (pick == slots_.size()) {
            pick = 0;
            for (size_t i = 1; i < slots_.size(); ++i) {
                if (slots_[i].last_used < slots_[pick].last_used) pick = i;
            }
            if (evicted) *evicted = true;
        }
        Slot& slot = slots_[pick];
        slot.in_use = true;
        slot.session_id = session_id;
        slot.resetCache();
        slot.last_used = clock_;
        return pick;
    }

    // Frees the session's slot; returns its index so the caller can clear that
    // sequence, or nothing if the session had no slot.
    std::optional<size_t> release(const std::string& session_id) {
        const auto index = find(session_id);
        if (index) clear(*index);
        return index;
    }

    void releaseAll() {
        for (size_t i = 0; i < slots_.size(); ++i) clear(i);
    }

private:
    void clear(size_t index) {
        Slot& slot = slots_[index];
        slot.in_use = false;
        slot.session_id.clear();
        slot.resetCache();
    }

    std::vector<Slot> slots_;
    uint64_t clock_ = 0;
};

}  // namespace llamacpp_kv
