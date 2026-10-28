// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "llama-embedding-engine.hpp"
#include <nlohmann/json.hpp>
#include <cerrno>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <cstring>
#include <limits>
#include <memory>

using json = nlohmann::ordered_json;

namespace {
int socket_fd = -1;

struct OutputMemory {
    uint8_t* data = nullptr;
    std::size_t capacity = 0;

    ~OutputMemory() {
        if (data) {
            ::munmap(data, 2 * capacity);
        }
    }

    void initialize(const json& init) {
        const int fd = init.at("embedding_shm_fd").get<int>();
        const auto bytes = init.at("embedding_shm_dir_bytes").get<std::size_t>();
        struct stat info {};

        if (fd < 0 || bytes == 0 ||
            bytes > std::numeric_limits<std::size_t>::max() / 2 ||
            ::fstat(fd, &info) != 0 || info.st_size < 0 ||
            static_cast<uint64_t>(info.st_size) < 2 * bytes) {
            throw std::invalid_argument("Invalid embedding shared memory");
        }

        void* mapping = ::mmap(nullptr, 2 * bytes, PROT_READ | PROT_WRITE,
                               MAP_SHARED, fd, 0);

        if (mapping == MAP_FAILED) {
            throw std::runtime_error("Cannot map embedding shared memory");
        }

        data = static_cast<uint8_t*>(mapping);
        capacity = bytes;
    }
};

void sendMessage(const json& message) {
    const std::string line = message.dump() + "\n";
    std::size_t offset = 0;

    while (offset < line.size()) {
        const auto count = ::send(socket_fd, line.data() + offset,
                                  line.size() - offset, MSG_NOSIGNAL);

        if (count < 0 && errno == EINTR) {
            continue;
        }

        if (count <= 0) {
            throw std::runtime_error("Embedding socket write failed");
        }

        offset += static_cast<std::size_t>(count);
    }
}

json readMessage() {
    static std::string buffer;

    while (true) {
        const auto end = buffer.find('\n');

        if (end != std::string::npos) {
            auto line = buffer.substr(0, end);
            buffer.erase(0, end + 1);
            return json::parse(line);
        }

        char chunk[65536];
        const auto count = ::read(socket_fd, chunk, sizeof(chunk));

        if (count < 0 && errno == EINTR) {
            continue;
        }

        if (count <= 0) {
            throw std::runtime_error("Embedding socket closed");
        }

        buffer.append(chunk, static_cast<std::size_t>(count));
    }
}

json execute(qai_forge::LlamaEmbeddingEngine& engine, OutputMemory& memory,
             const json& command) {
    std::string event_id;

    try {
        event_id = command.value("event_id", "");

        if (command.value("type", "") != "EMBED") {
            throw std::invalid_argument("Expected EMBED command");
        }

        qai_forge::EmbeddingEngineRequest request;
        request.model_id = command.at("model").get<std::string>();
        const auto& inputs = command.at("inputs");

        if (!inputs.is_array() || inputs.size() > 64) {
            throw std::invalid_argument("Invalid embedding batch");
        }

        if (inputs.empty()) {
            throw std::invalid_argument("Empty embedding batch");
        }

        for (const auto& parts : inputs) {
            if (parts.empty()) {
                throw std::invalid_argument("Empty embedding input");
            }

            if (!parts.is_array()) {
                throw std::invalid_argument("Invalid input parts");
            }

            qai_forge::EmbeddingEngineInput input;

            for (const auto& part : parts) {
                if (part.is_string()) {
                    auto text = part.get<std::string>();

                    if (text.empty()) {
                        throw std::invalid_argument("Empty embedding text");
                    }

                    input.text_parts.push_back(std::move(text));
                } else if (part.is_object() && input.image.empty()) {
                    const auto& offset_value = part.at("image_offset");
                    const auto& size_value = part.at("image_bytes");

                    if (!offset_value.is_number_unsigned() ||
                        !size_value.is_number_unsigned()) {
                        throw std::invalid_argument("Invalid image bounds");
                    }

                    const auto offset = offset_value.get<std::size_t>();
                    const auto bytes = size_value.get<std::size_t>();

                    if (!bytes || bytes > 8u * 1024u * 1024u ||
                        offset > memory.capacity ||
                        bytes > memory.capacity - offset) {
                        throw std::invalid_argument("Image exceeds shared memory bounds");
                    }

                    input.image_before_text = input.text_parts.empty();
                    input.image.assign(memory.data + offset, memory.data + offset + bytes);
                } else {
                    throw std::invalid_argument("Invalid or repeated image part");
                }
            }

            if (!input.image.empty() && input.text_parts.size() != 1) {
                throw std::invalid_argument("Joint input requires exactly one text part");
            }

            request.inputs.push_back(std::move(input));
        }

        const auto dimensions = static_cast<std::size_t>(engine.nativeDimension());

        if (dimensions == 0 || dimensions > memory.capacity / sizeof(float) ||
            request.inputs.size() > memory.capacity / sizeof(float) / dimensions) {
            throw std::invalid_argument("Embedding output exceeds shared-memory capacity");
        }

        auto result = engine.embed(request);
        const auto stride = dimensions * sizeof(float);

        for (std::size_t i = 0; i < result.embeddings.size(); ++i) {
            std::memcpy(memory.data + memory.capacity + i * stride,
                        result.embeddings[i].data(), stride);
        }

        return {{"type", "EMBED_RESULT"}, {"event_id", event_id},
                {"model", engine.modelId()}, {"count", result.embeddings.size()},
                {"dimensions", dimensions}, {"output_offset", memory.capacity},
                {"output_bytes", result.embeddings.size() * stride},
                {"prompt_tokens", result.prompt_tokens}};
    } catch (const std::invalid_argument& e) {
        return {{"type", "ERROR"}, {"event_id", event_id},
                {"message", e.what()}, {"http_status", 400}};
    } catch (const json::exception& e) {
        return {{"type", "ERROR"}, {"event_id", event_id},
                {"message", e.what()}, {"http_status", 400}};
    } catch (const std::exception& e) {
        return {{"type", "ERROR"}, {"event_id", event_id},
                {"message", e.what()}, {"http_status", 500}};
    }
}
} // namespace

int main() {
    try {
        const char* fd = std::getenv("LLM_SOCKET_FD");

        if (!fd) {
            throw std::runtime_error("LLM_SOCKET_FD is not set");
        }

        socket_fd = std::stoi(fd);

        if (socket_fd < 0) {
            throw std::runtime_error("Invalid socket descriptor");
        }

        sendMessage({{"type", "READY"}});

        OutputMemory memory;
        std::unique_ptr<qai_forge::LlamaEmbeddingEngine> engine;

        try {
            const auto init = readMessage();

            if (init.value("type", "") != "INIT") {
                throw std::invalid_argument("Expected INIT");
            }

            // Apply the admitted provider selector before backend discovery.
            // Each embedding runtime has its own process, so this does not
            // mutate the environment of another resident model.
            if (init.contains("llamacpp")) {
                const auto selector =
                    init.at("llamacpp").value("hexagon_devices", "");
                if (!selector.empty() &&
                    ::setenv("GGML_HEXAGON_DEVICES", selector.c_str(), 1) != 0) {
                    throw std::runtime_error("Cannot apply Hexagon device selector");
                }
            }

            memory.initialize(init);
            engine = std::make_unique<qai_forge::LlamaEmbeddingEngine>();

            qai_forge::EmbeddingEngineConfig config;
            config.model_id     = init.at("model").get<std::string>();
            config.model_path   = init.at("model_path").get<std::string>();
            config.mmproj_path  = init.value("mmproj_path", "");
            config.context_size = init.value("context_size", 4096);
            config.threads      = init.value("threads", 1);
            config.pooling_type = init.value("pooling_type", "model");
            // Orchestration owns normalize -> truncate -> renormalize.
            config.normalize    = false;

            engine->initialize(config);

            const char* selector = std::getenv("GGML_HEXAGON_DEVICES");
            sendMessage({{"type", "READY"}, {"embedding_mode", true},
                         {"provider", "llamacpp"},
                         {"llamacpp", {{"hexagon_devices", selector ? selector : ""}}},
                         {"native_dimensions", engine->nativeDimension()}});
        } catch (const std::exception& e) {
            sendMessage({{"type", "ERROR"}, {"message", e.what()}});
            return 1;
        }

        while (true) {
            const auto command = readMessage();

            if (command.value("type", "") == "SHUTDOWN") {
                break;
            }

            sendMessage(execute(*engine, memory, command));
        }

        return 0;
    } catch (const std::exception& e) {
        std::cerr << "[LlamaCppEmbeddingWorker] " << e.what() << '\n';
        return 1;
    }
}
