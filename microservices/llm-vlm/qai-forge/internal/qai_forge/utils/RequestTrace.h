// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#pragma once

#include <chrono>
#include <ctime>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace qai_forge {
namespace utils {

// Per-request named timestamp trail, broken down by pipeline stage.
// Mutex is belt-and-suspenders; a job has one owning thread at a time.
//
// Marks are wall-clock timestamps, correlatable with LOG_* lines.
// For elapsed-duration math, callers should keep their own steady_clock pair.
class RequestTrace {
public:
    using Clock = std::chrono::system_clock;

    // Pipeline has at most 7 marks today (reserved, dispatched/backlogged,
    // run_started, backend_execute_start/end, completed); reserve upfront so
    // mark() never reallocates mid-request on the hot path.
    static constexpr std::size_t kExpectedMarks = 8;

    RequestTrace() { marks_.reserve(kExpectedMarks); }

    void mark(std::string stage) { mark(std::move(stage), Clock::now()); }

    void mark(std::string stage, Clock::time_point at) {
        std::lock_guard<std::mutex> lock(mutex_);
        marks_.emplace_back(std::move(stage), at);
    }

    // Renders marks as "stage=YYYY-MM-DD HH:MM:SS.mmm", matching Logger's format.
    std::string formatMarks() const {
        std::lock_guard<std::mutex> lock(mutex_);
        std::ostringstream out;
        for (const auto& [stage, at] : marks_) {
            if (out.tellp() > 0) {
                out << ' ';
            }
            out << stage << '=' << formatTimestamp(at);
        }
        return out.str();
    }

private:
    static std::string formatTimestamp(Clock::time_point at) {
        const auto at_t = Clock::to_time_t(at);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            at.time_since_epoch()) % 1000;

        std::tm tm_buf{};
        localtime_r(&at_t, &tm_buf);

        std::ostringstream out;
        out << std::put_time(&tm_buf, "%Y-%m-%d %H:%M:%S")
            << '.' << std::setw(3) << std::setfill('0') << ms.count();
        return out.str();
    }

    mutable std::mutex mutex_;
    std::vector<std::pair<std::string, Clock::time_point>> marks_;
};

} // namespace utils
} // namespace qai_forge
