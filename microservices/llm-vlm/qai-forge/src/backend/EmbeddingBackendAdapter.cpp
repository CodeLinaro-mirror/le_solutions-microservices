// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qai_forge/backend/EmbeddingBackendAdapter.h"
#include "qai_forge/backend/IPlacementAwareEmbeddingBackend.h"

#include <stdexcept>
#include <utility>

EmbeddingBackendAdapter::EmbeddingBackendAdapter(
    std::unique_ptr<qai_forge::IEmbeddingBackend> impl)
    : impl_(std::move(impl)) {
    if (!impl_) {
        throw std::invalid_argument(
            "EmbeddingBackendAdapter requires a backend implementation");
    }
}

std::string EmbeddingBackendAdapter::name() const {
    return impl_->name();
}

void EmbeddingBackendAdapter::loadModel(const std::string& model_id) {
    impl_->loadModel(model_id);
}

void EmbeddingBackendAdapter::loadModel(
    const qai_forge::execution::RuntimeLaunchRequest& request) {
    if (auto* placement_aware =
            dynamic_cast<IPlacementAwareEmbeddingBackend*>(impl_.get())) {
        placement_aware->loadModel(request);
    } else {
        impl_->loadModel(request.model_id);
    }
}

qai_forge::EmbeddingResponse EmbeddingBackendAdapter::embed(
    const qai_forge::EmbeddingRequest& request) {
    return impl_->embed(request);
}

bool EmbeddingBackendAdapter::isHealthy() const {
    return impl_->isHealthy();
}

void EmbeddingBackendAdapter::unloadModel(bool force) {
    impl_->unloadModel(force);
}

void EmbeddingBackendAdapter::terminateWorker(bool force) {
    impl_->terminateWorker(force);
}
