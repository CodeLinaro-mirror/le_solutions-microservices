// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "imsdk_bridge/ImsdkPostprocessAdapter.h"
#include "imsdk_bridge/qti_ml_post_process_abi.h"

#include <nlohmann/json.hpp>

#include <mutex>
#include <stdexcept>

namespace imsdk_bridge {

namespace {

TensorType toImsdkType(postproc_abi::DataType dt) {
    switch (dt) {
        case postproc_abi::DataType::FLOAT32: return TensorType::kFloat32;
        case postproc_abi::DataType::FLOAT16: return TensorType::kFloat16;
        case postproc_abi::DataType::INT32:   return TensorType::kInt32;
        case postproc_abi::DataType::INT16:   return TensorType::kInt16;
        case postproc_abi::DataType::INT8:    return TensorType::kInt8;
        case postproc_abi::DataType::UINT8:   return TensorType::kUint8;
        case postproc_abi::DataType::UINT16:  return TensorType::kUint16;
        default:                              return TensorType::kUint8;
    }
}

// Builds the IMSDK Tensors vector — zero-copy, each entry's `data` points
// directly into the corresponding OutputTensor's own buffer.
Tensors toImsdkTensors(const std::vector<postproc_abi::OutputTensor>& raw,
                        const postproc_abi::RequestConfig& cfg) {
    Tensors out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        const auto& t = raw[i];
        Tensor tensor;
        tensor.type = toImsdkType(t.dtype);
        tensor.name = t.name;
        for (int64_t d : t.shape) tensor.dimensions.push_back(static_cast<uint32_t>(d));
        tensor.data = const_cast<void*>(static_cast<const void*>(t.data));
        tensor.qscale  = (i < cfg.output_specs.size()) ? cfg.output_specs[i].quant_scale : 1.0f;
        tensor.qoffset = (i < cfg.output_specs.size())
            ? static_cast<float>(cfg.output_specs[i].quant_zero_point) : 0.0f;
        out.push_back(std::move(tensor));
    }
    return out;
}

nlohmann::json classificationsToJson(const std::vector<ImageClassification>& preds) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& c : preds) arr.push_back({{"name", c.name}, {"confidence", c.confidence}});
    return {{"classifications", arr}};
}

nlohmann::json audioClassificationsToJson(const std::vector<AudioClassification>& preds) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& c : preds) arr.push_back({{"name", c.name}, {"confidence", c.confidence}});
    return {{"classifications", arr}};
}

nlohmann::json detectionsToJson(const std::vector<ObjectDetection>& preds) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& d : preds) {
        nlohmann::json entry = {
            {"name", d.name}, {"score", d.confidence},
            {"bbox", {d.left, d.top, d.right, d.bottom}},
        };
        if (d.landmarks.has_value()) {
            nlohmann::json lm = nlohmann::json::array();
            for (const auto& kp : d.landmarks.value()) lm.push_back({kp.x, kp.y});
            entry["landmarks"] = lm;
        }
        arr.push_back(std::move(entry));
    }
    return {{"detections", arr}};
}

nlohmann::json posesToJson(const std::vector<PoseEstimation>& preds) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& p : preds) {
        nlohmann::json kps = nlohmann::json::array();
        for (const auto& kp : p.keypoints) {
            kps.push_back({{"name", kp.name}, {"x", kp.x}, {"y", kp.y}, {"confidence", kp.confidence}});
        }
        nlohmann::json links = nlohmann::json::array();
        if (p.links.has_value()) {
            for (const auto& link : p.links.value()) {
                links.push_back({
                    {"from", {{"name", link.l_kp.name}, {"x", link.l_kp.x}, {"y", link.l_kp.y}}},
                    {"to",   {{"name", link.r_kp.name}, {"x", link.r_kp.x}, {"y", link.r_kp.y}}},
                });
            }
        }
        arr.push_back({{"confidence", p.confidence}, {"keypoints", kps}, {"links", links}});
    }
    return {{"poses", arr}};
}

nlohmann::json segmentationsToJson(const std::vector<Segmentation>& preds) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& s : preds) {
        arr.push_back({
            {"n_rows", s.n_rows}, {"n_columns", s.n_columns},
            {"labels", s.labels}, {"colors", s.colors},
        });
    }
    return {{"segmentations", arr}};
}

nlohmann::json depthMapsToJson(const std::vector<DepthMap>& preds) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& d : preds) {
        arr.push_back({
            {"n_rows", d.n_rows}, {"n_columns", d.n_columns},
            {"values", d.values}, {"colors", d.colors},
        });
    }
    return {{"depth_maps", arr}};
}

}  // namespace

ImsdkPostprocessAdapter::ImsdkPostprocessAdapter(
    std::shared_ptr<ImsdkModuleHandle> handle,
    std::string name,
    std::string imsdk_type,
    postproc_abi::PluginDescription description)
    : handle_(std::move(handle)), name_(std::move(name)),
      imsdk_type_(std::move(imsdk_type)), description_(std::move(description)) {}

postproc_abi::PluginDescription ImsdkPostprocessAdapter::pluginInfo() const {
    return description_;
}

std::string ImsdkPostprocessAdapter::process(
    const std::vector<postproc_abi::OutputTensor>& raw,
    const postproc_abi::RequestConfig& cfg) const {

    // IMSDK's Configure()/Process() pair was designed for a single-threaded
    // GStreamer pipeline, not our concurrent-request-thread model — serialize
    // all calls on this module instance through one mutex. Configure() is
    // re-invoked only when the labels path changes, matching how a
    // GStreamer pipeline configures once per negotiated caps.
    static std::mutex call_mutex;
    static std::string configured_labels;
    std::lock_guard<std::mutex> lock(call_mutex);

    IModule* module = handle_->module();
    if (configured_labels != cfg.labels_path) {
        if (!module->Configure(cfg.labels_path, "")) {
            throw std::runtime_error("imsdk module '" + name_ + "' Configure() failed");
        }
        configured_labels = cfg.labels_path;
    }

    Tensors tensors = toImsdkTensors(raw, cfg);
    Dictionary mlparams;
    std::any output;

    if (imsdk_type_ == "image-classification") output = std::vector<ImageClassification>();
    else if (imsdk_type_ == "audio-classification") output = std::vector<AudioClassification>();
    else if (imsdk_type_ == "object-detection") output = std::vector<ObjectDetection>();
    else if (imsdk_type_ == "pose-estimation") output = std::vector<PoseEstimation>();
    else if (imsdk_type_ == "image-segmentation") output = std::vector<Segmentation>();
    else if (imsdk_type_ == "depth-estimation") output = std::vector<DepthMap>();
    else throw std::runtime_error("imsdk module '" + name_ + "' type '" + imsdk_type_ + "' not supported by bridge");

    if (!module->Process(tensors, mlparams, output)) {
        throw std::runtime_error("imsdk module '" + name_ + "' Process() failed");
    }

    nlohmann::json result;
    if (imsdk_type_ == "image-classification") {
        result = classificationsToJson(std::any_cast<std::vector<ImageClassification>&>(output));
    } else if (imsdk_type_ == "audio-classification") {
        result = audioClassificationsToJson(std::any_cast<std::vector<AudioClassification>&>(output));
    } else if (imsdk_type_ == "object-detection") {
        result = detectionsToJson(std::any_cast<std::vector<ObjectDetection>&>(output));
    } else if (imsdk_type_ == "pose-estimation") {
        result = posesToJson(std::any_cast<std::vector<PoseEstimation>&>(output));
    } else if (imsdk_type_ == "image-segmentation") {
        result = segmentationsToJson(std::any_cast<std::vector<Segmentation>&>(output));
    } else if (imsdk_type_ == "depth-estimation") {
        result = depthMapsToJson(std::any_cast<std::vector<DepthMap>&>(output));
    }

    return result.dump();
}

}  // namespace imsdk_bridge
