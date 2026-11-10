// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

// Vendored copy of IMSDK's gst-plugin-mlpostprocess/modules/
// qti-ml-post-process.h — the stable IModule ABI every
// libml-postprocess-<name>.so module implements. Must stay byte-identical
// to IMSDK's own header: IModule::Process() fills a std::any whose exact
// struct layout (ObjectDetection, PoseEstimation, etc.) must match this
// definition for std::any_cast<T> on our side to succeed. Same toolchain-
// coupled C++ virtual-ABI pattern as postproc_abi::IPostprocess — not a
// portable C ABI.

#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include <any>
#include <unordered_map>
#include <optional>
#include <functional>

#define ML_POST_PROCESS_MODULE_NEW_FUNC "NewModule"

using LogCallback = std::function<void(uint32_t level, const char* msg)>;

enum LogLevel : uint32_t {
  kError,
  kWarning,
  kInfo,
  kDebug,
  kTrace,
  kLog,
};

enum TensorType : uint32_t {
  kInt8,
  kUint8,
  kInt16,
  kUint16,
  kInt32,
  kUint32,
  kInt64,
  kUint64,
  kFloat16,
  kFloat32,
};

struct Tensor {
  TensorType            type;
  std::string           name;
  std::vector<uint32_t> dimensions;
  void*                 data;
  float                 qscale;
  float                 qoffset;

  Tensor()
      : type(TensorType::kUint8), name("unknown"), dimensions(0),
        data(nullptr), qscale(1.0), qoffset(0.0) {};

  Tensor(TensorType type, std::string name, std::vector<uint32_t>& dimensions,
         void* data, float qscale, float qoffset)
      : type(type), name(name), dimensions(dimensions), data(data),
        qscale(qscale), qoffset(qoffset) {};
};

typedef std::vector<Tensor> Tensors;
typedef std::unordered_map<std::string, std::any> Dictionary;

struct AudioClassification {
  std::string               name;
  float                     confidence;
  std::optional<uint32_t>   color;
  std::optional<Dictionary> xtraparams;

  AudioClassification() : name("unknown"), confidence(0) {};
  AudioClassification(std::string name, float confidence)
      : name(name), confidence(confidence) {};
};
typedef std::vector<AudioClassification> AudioClassifications;

struct ImageClassification {
  std::string               name;
  float                     confidence;
  std::optional<uint32_t>   color;
  std::optional<Dictionary> xtraparams;

  ImageClassification() : name("unknown"), confidence(0) {};
  ImageClassification(std::string name, float confidence)
      : name(name), confidence(confidence) {};
};
typedef std::vector<ImageClassification> ImageClassifications;

struct Keypoint {
  std::string             name;
  float                   x;
  float                   y;
  float                   confidence;
  std::optional<uint32_t> color;

  Keypoint() : name("unknown"), x(0), y(0), confidence(0.0) {};
  Keypoint(std::string name, float x, float y, float confidence)
      : name(name), x(x), y(y), confidence(confidence) {};
};
typedef std::vector<Keypoint> Keypoints;

struct KeypointLink {
  Keypoint                l_kp;
  Keypoint                r_kp;
  std::optional<uint32_t> color;

  KeypointLink(Keypoint l_kp, Keypoint r_kp) : l_kp(l_kp), r_kp(r_kp) {};
};
typedef std::vector<KeypointLink> KeypointLinks;

struct PoseEstimation {
  std::string                  name;
  float                        confidence;
  Keypoints                    keypoints;
  std::optional<KeypointLinks> links;
  std::optional<Dictionary>    xtraparams;

  PoseEstimation() : name("unknown"), confidence(0), keypoints() {};
  PoseEstimation(std::string name, float confidence, Keypoints& keypoints)
      : name(name), confidence(confidence), keypoints(keypoints) {};
};
typedef std::vector<PoseEstimation> PoseEstimations;

struct ObjectDetection {
  std::string               name;
  float                     confidence;
  float                     left;
  float                     top;
  float                     right;
  float                     bottom;
  std::optional<uint32_t>   color;
  std::optional<Keypoints>  landmarks;
  std::optional<Dictionary> xtraparams;

  ObjectDetection()
      : name("unknown"), confidence(0), left(0), top(0), right(0), bottom(0) {};
  ObjectDetection(float left, float top, float right, float bottom)
      : left(left), top(top), right(right), bottom(bottom) {};
  ObjectDetection(std::string& name, float confidence, float left, float top,
                  float right, float bottom)
      : name(name), confidence(confidence), left(left), top(top),
        right(right), bottom(bottom) {};
};
typedef std::vector<ObjectDetection> ObjectDetections;

struct Segmentation {
  std::vector<std::string>  labels;
  std::vector<uint32_t>     colors;
  uint32_t                  n_rows;
  uint32_t                  n_columns;
  std::optional<Dictionary> xtraparams;

  Segmentation() : labels(), colors(), n_rows(0), n_columns(0) {};
  Segmentation(std::vector<std::string>& labels, std::vector<uint32_t>& colors,
               uint32_t n_rows, uint32_t n_columns)
      : labels(labels), colors(colors), n_rows(n_rows), n_columns(n_columns) {};
};
typedef std::vector<Segmentation> Segmentations;

struct DepthMap {
  std::vector<double>       values;
  std::vector<uint32_t>     colors;
  uint32_t                  n_rows;
  uint32_t                  n_columns;
  std::optional<Dictionary> xtraparams;

  DepthMap() : values(), colors(), n_rows(0), n_columns(0) {};
  DepthMap(std::vector<double>& values, std::vector<uint32_t>& colors,
           uint32_t n_rows, uint32_t n_columns)
      : values(values), colors(colors), n_rows(n_rows), n_columns(n_columns) {};
};
typedef std::vector<DepthMap> DepthMaps;

// IMSDK's post-processing module interface — vtable must match exactly.
class IModule {
 public:
  virtual ~IModule() {};
  virtual std::string Caps() = 0;
  virtual bool Configure(const std::string& labels_file,
                         const std::string& json_settings) = 0;
  virtual bool Process(const Tensors& tensors, Dictionary& mlparams,
                       std::any& output) = 0;
};

extern "C" IModule* NewModule(LogCallback logger);
