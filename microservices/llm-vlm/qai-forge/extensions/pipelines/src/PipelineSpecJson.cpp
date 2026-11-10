// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qai_forge/extensions/pipelines/PipelineSpecJson.h"

#include <cstring>
#include <stdexcept>

namespace qai_forge::pipelines {

namespace {

// Encodes raw tensor bytes into a JSON numeric array keyed by datatype —
// mirrors QAIServe's InferController::encodeDataArray so pipeline tensor
// outputs carry real data, not just metadata.
nlohmann::json encodeTensorDataArray(const OutputTensor& tensor) {
    const uint8_t* bytes = tensor.bytes();
    const size_t size = tensor.size();
    nlohmann::json arr = nlohmann::json::array();
    switch (tensor.dtype) {
        case TensorDataType::FLOAT32:
            for (size_t i = 0; i + 3 < size; i += 4) {
                float v; std::memcpy(&v, bytes + i, 4); arr.push_back(v);
            }
            break;
        case TensorDataType::INT32:
            for (size_t i = 0; i + 3 < size; i += 4) {
                int32_t v; std::memcpy(&v, bytes + i, 4); arr.push_back(v);
            }
            break;
        case TensorDataType::INT8:
            for (size_t i = 0; i < size; ++i) arr.push_back(static_cast<int8_t>(bytes[i]));
            break;
        case TensorDataType::UINT8:
            for (size_t i = 0; i < size; ++i) arr.push_back(bytes[i]);
            break;
        case TensorDataType::INT16:
            for (size_t i = 0; i + 1 < size; i += 2) {
                int16_t v; std::memcpy(&v, bytes + i, 2); arr.push_back(v);
            }
            break;
        case TensorDataType::UINT16:
            for (size_t i = 0; i + 1 < size; i += 2) {
                uint16_t v; std::memcpy(&v, bytes + i, 2); arr.push_back(v);
            }
            break;
        default:
            for (size_t i = 0; i < size; ++i) arr.push_back(bytes[i]);
            break;
    }
    return arr;
}

// Inverse of encodeTensorDataArray(); mirrors InferController's decoder.
void decodeTensorDataArray(OutputTensor& tensor, const nlohmann::json& data_arr) {
    const size_t n = data_arr.size();
    switch (tensor.dtype) {
        case TensorDataType::FLOAT32:
            tensor.data.resize(n * 4);
            for (size_t i = 0; i < n; ++i) {
                float v = data_arr[i].get<float>();
                std::memcpy(tensor.data.data() + i * 4, &v, 4);
            }
            break;
        case TensorDataType::INT32:
            tensor.data.resize(n * 4);
            for (size_t i = 0; i < n; ++i) {
                int32_t v = data_arr[i].get<int32_t>();
                std::memcpy(tensor.data.data() + i * 4, &v, 4);
            }
            break;
        case TensorDataType::INT8:
            tensor.data.resize(n);
            for (size_t i = 0; i < n; ++i)
                tensor.data[i] = static_cast<uint8_t>(static_cast<int8_t>(data_arr[i].get<int>()));
            break;
        case TensorDataType::UINT8:
            tensor.data.resize(n);
            for (size_t i = 0; i < n; ++i)
                tensor.data[i] = static_cast<uint8_t>(data_arr[i].get<int>());
            break;
        case TensorDataType::INT16:
        case TensorDataType::UINT16:
            tensor.data.resize(n * 2);
            for (size_t i = 0; i < n; ++i) {
                uint16_t v = static_cast<uint16_t>(data_arr[i].get<int>());
                std::memcpy(tensor.data.data() + i * 2, &v, 2);
            }
            break;
        default:
            tensor.data.resize(n);
            for (size_t i = 0; i < n; ++i)
                tensor.data[i] = static_cast<uint8_t>(data_arr[i].get<int>());
            break;
    }
}

std::map<std::string, std::string> parseStringMap(const nlohmann::json& j,
                                                    const std::string& context) {
    std::map<std::string, std::string> out;
    if (j.is_null()) return out;
    if (!j.is_object()) {
        throw PipelineSpecError(context + ": expected a JSON object");
    }
    for (auto it = j.begin(); it != j.end(); ++it) {
        if (!it.value().is_string()) {
            throw PipelineSpecError(context + "." + it.key() + ": expected a string value");
        }
        out[it.key()] = it.value().get<std::string>();
    }
    return out;
}

std::vector<std::string> parseStringArray(const nlohmann::json& j, const std::string& context) {
    std::vector<std::string> out;
    if (j.is_null()) return out;
    if (!j.is_array()) {
        throw PipelineSpecError(context + ": expected a JSON array");
    }
    for (const auto& item : j) {
        if (!item.is_string()) {
            throw PipelineSpecError(context + ": array elements must be strings");
        }
        out.push_back(item.get<std::string>());
    }
    return out;
}

StageKind parseStageKind(const std::string& s, const std::string& stage_id) {
    if (s == "model") return StageKind::Model;
    if (s == "transform") return StageKind::Transform;
    if (s == "map") return StageKind::Map;
    if (s == "repeat") return StageKind::Repeat;
    if (s == "const") return StageKind::Const;
    throw PipelineSpecError("stage '" + stage_id + "': unknown kind '" + s + "'");
}

PipelineStageSpec parseStage(const nlohmann::json& j);
bool looksLikeTensorJson(const nlohmann::json& j);

std::vector<PipelineStageSpec> parseStageArray(const nlohmann::json& j, const std::string& context) {
    std::vector<PipelineStageSpec> out;
    if (!j.is_array()) {
        throw PipelineSpecError(context + ": expected a JSON array of stages");
    }
    for (const auto& item : j) {
        out.push_back(parseStage(item));
    }
    return out;
}

ModelStageSpec parseModelStage(const nlohmann::json& j, const std::string& stage_id) {
    ModelStageSpec m;
    if (!j.contains("model") || !j.at("model").is_string()) {
        throw PipelineSpecError("stage '" + stage_id + "': model.model must be a string");
    }
    m.model = j.at("model").get<std::string>();
    m.is_generative = j.value("is_generative", false);
    m.inputs = parseStringMap(j.value("inputs", nlohmann::json::object()),
                               "stage '" + stage_id + "'.model.inputs");
    if (j.contains("prompt_edge") && j.at("prompt_edge").is_string()) {
        m.prompt_edge = j.at("prompt_edge").get<std::string>();
    }
    if (j.contains("messages_edge") && j.at("messages_edge").is_string()) {
        m.messages_edge = j.at("messages_edge").get<std::string>();
    }
    if (m.is_generative && !m.prompt_edge.has_value() && !m.messages_edge.has_value()) {
        throw PipelineSpecError(
            "stage '" + stage_id + "': generative model stage requires prompt_edge or messages_edge");
    }
    if (m.is_generative && m.prompt_edge.has_value() && m.messages_edge.has_value()) {
        throw PipelineSpecError(
            "stage '" + stage_id + "': generative model stage must set exactly one of prompt_edge/messages_edge");
    }
    return m;
}

TransformStageSpec parseTransformStage(const nlohmann::json& j, const std::string& stage_id) {
    TransformStageSpec t;
    if (!j.contains("transform") || !j.at("transform").is_string()) {
        throw PipelineSpecError("stage '" + stage_id + "': transform.transform must be a string");
    }
    t.transform = j.at("transform").get<std::string>();
    t.inputs = parseStringMap(j.value("inputs", nlohmann::json::object()),
                               "stage '" + stage_id + "'.transform.inputs");
    t.params = parseStringMap(j.value("params", nlohmann::json::object()),
                               "stage '" + stage_id + "'.transform.params");
    t.param_edges = parseStringMap(j.value("param_edges", nlohmann::json::object()),
                                    "stage '" + stage_id + "'.transform.param_edges");
    return t;
}

std::shared_ptr<MapStageSpec> parseMapStage(const nlohmann::json& j, const std::string& stage_id) {
    auto m = std::make_shared<MapStageSpec>();
    if (!j.contains("over") || !j.at("over").is_string()) {
        throw PipelineSpecError("stage '" + stage_id + "': map.over must be a string");
    }
    m->over = j.at("over").get<std::string>();
    if (!j.contains("item_binding") || !j.at("item_binding").is_string()) {
        throw PipelineSpecError("stage '" + stage_id + "': map.item_binding must be a string");
    }
    m->item_binding = j.at("item_binding").get<std::string>();
    m->inputs = parseStringMap(j.value("inputs", nlohmann::json::object()),
                                "stage '" + stage_id + "'.map.inputs");
    m->body = parseStageArray(j.value("body", nlohmann::json::array()),
                               "stage '" + stage_id + "'.map.body");
    if (!j.contains("collect") || !j.at("collect").is_string()) {
        throw PipelineSpecError("stage '" + stage_id + "': map.collect must be a string");
    }
    m->collect = j.at("collect").get<std::string>();
    m->on_error = j.value("on_error", std::string("abort"));
    if (m->on_error != "abort" && m->on_error != "skip") {
        throw PipelineSpecError("stage '" + stage_id + "': map.on_error must be 'abort' or 'skip'");
    }
    return m;
}

std::shared_ptr<RepeatStageSpec> parseRepeatStage(const nlohmann::json& j, const std::string& stage_id) {
    auto r = std::make_shared<RepeatStageSpec>();
    if (!j.contains("count") || !j.at("count").is_number_integer()) {
        throw PipelineSpecError("stage '" + stage_id + "': repeat.count must be an integer");
    }
    r->count = j.at("count").get<int>();
    r->inputs = parseStringMap(j.value("inputs", nlohmann::json::object()),
                                "stage '" + stage_id + "'.repeat.inputs");
    r->carry_names = parseStringArray(j.value("carry_names", nlohmann::json::array()),
                                       "stage '" + stage_id + "'.repeat.carry_names");
    r->body = parseStageArray(j.value("body", nlohmann::json::array()),
                               "stage '" + stage_id + "'.repeat.body");
    if (j.contains("index_binding") && j.at("index_binding").is_string()) {
        r->index_binding = j.at("index_binding").get<std::string>();
    }
    return r;
}

ConstStageSpec parseConstStage(const nlohmann::json& j, const std::string& stage_id) {
    ConstStageSpec c;
    if (looksLikeTensorJson(j)) {
        OutputTensor tensor;
        tensor.dtype = tensorDataTypeFromString(j.at("datatype").get<std::string>());
        for (const auto& d : j.at("shape")) tensor.shape.push_back(d.get<int64_t>());
        if (j.contains("data")) decodeTensorDataArray(tensor, j.at("data"));
        c.tensor_value = std::move(tensor);
    } else {
        if (!j.contains("value")) {
            throw PipelineSpecError("stage '" + stage_id + "': const requires a 'value' field");
        }
        c.json_value = j.at("value");
    }
    return c;
}

PipelineStageSpec parseStage(const nlohmann::json& j) {
    if (!j.is_object()) {
        throw PipelineSpecError("stage: expected a JSON object");
    }
    if (!j.contains("id") || !j.at("id").is_string()) {
        throw PipelineSpecError("stage: missing/invalid 'id'");
    }
    PipelineStageSpec stage;
    stage.id = j.at("id").get<std::string>();

    if (!j.contains("kind") || !j.at("kind").is_string()) {
        throw PipelineSpecError("stage '" + stage.id + "': missing/invalid 'kind'");
    }
    stage.kind = parseStageKind(j.at("kind").get<std::string>(), stage.id);
    stage.outputs = parseStringArray(j.value("outputs", nlohmann::json::array()),
                                      "stage '" + stage.id + "'.outputs");

    switch (stage.kind) {
        case StageKind::Model:
            if (!j.contains("model")) {
                throw PipelineSpecError("stage '" + stage.id + "': kind=model requires 'model' object");
            }
            stage.model = parseModelStage(j.at("model"), stage.id);
            break;
        case StageKind::Transform:
            if (!j.contains("transform")) {
                throw PipelineSpecError("stage '" + stage.id + "': kind=transform requires 'transform' object");
            }
            stage.transform = parseTransformStage(j.at("transform"), stage.id);
            break;
        case StageKind::Map:
            if (!j.contains("map")) {
                throw PipelineSpecError("stage '" + stage.id + "': kind=map requires 'map' object");
            }
            stage.map_spec = parseMapStage(j.at("map"), stage.id);
            break;
        case StageKind::Repeat:
            if (!j.contains("repeat")) {
                throw PipelineSpecError("stage '" + stage.id + "': kind=repeat requires 'repeat' object");
            }
            stage.repeat_spec = parseRepeatStage(j.at("repeat"), stage.id);
            break;
        case StageKind::Const:
            if (!j.contains("const")) {
                throw PipelineSpecError("stage '" + stage.id + "': kind=const requires 'const' object");
            }
            stage.const_spec = parseConstStage(j.at("const"), stage.id);
            break;
    }

    return stage;
}

bool looksLikeTensorJson(const nlohmann::json& j) {
    return j.is_object() && j.contains("datatype") && j.contains("shape") && j.contains("data");
}

} // namespace

PipelineSpec PipelineSpecJson::parse(const nlohmann::json& doc) {
    if (!doc.is_object()) {
        throw PipelineSpecError("pipeline spec: expected a JSON object");
    }
    PipelineSpec spec;
    if (!doc.contains("name") || !doc.at("name").is_string()) {
        throw PipelineSpecError("pipeline spec: missing/invalid 'name'");
    }
    spec.name = doc.at("name").get<std::string>();
    spec.inputs = parseStringArray(doc.value("inputs", nlohmann::json::array()),
                                    "pipeline '" + spec.name + "'.inputs");
    spec.stages = parseStageArray(doc.value("stages", nlohmann::json::array()),
                                   "pipeline '" + spec.name + "'.stages");
    spec.outputs = parseStringArray(doc.value("outputs", nlohmann::json::array()),
                                     "pipeline '" + spec.name + "'.outputs");
    return spec;
}

PipelineSpec PipelineSpecJson::parse(const std::string& text) {
    nlohmann::json doc;
    try {
        doc = nlohmann::json::parse(text);
    } catch (const std::exception& e) {
        throw PipelineSpecError(std::string("pipeline spec: JSON parse error: ") + e.what());
    }
    return parse(doc);
}

namespace {

nlohmann::json stringMapToJson(const std::map<std::string, std::string>& m) {
    nlohmann::json j = nlohmann::json::object();
    for (const auto& [k, v] : m) j[k] = v;
    return j;
}

nlohmann::json stageToJson(const PipelineStageSpec& stage) {
    nlohmann::json j;
    j["id"] = stage.id;
    j["kind"] = stageKindToString(stage.kind);
    j["outputs"] = stage.outputs;

    switch (stage.kind) {
        case StageKind::Model: {
            nlohmann::json m;
            m["model"] = stage.model->model;
            m["is_generative"] = stage.model->is_generative;
            m["inputs"] = stringMapToJson(stage.model->inputs);
            if (stage.model->prompt_edge.has_value()) m["prompt_edge"] = *stage.model->prompt_edge;
            if (stage.model->messages_edge.has_value()) m["messages_edge"] = *stage.model->messages_edge;
            j["model"] = m;
            break;
        }
        case StageKind::Transform: {
            nlohmann::json t;
            t["transform"] = stage.transform->transform;
            t["inputs"] = stringMapToJson(stage.transform->inputs);
            t["params"] = stringMapToJson(stage.transform->params);
            j["transform"] = t;
            break;
        }
        case StageKind::Map: {
            nlohmann::json m;
            m["over"] = stage.map_spec->over;
            m["item_binding"] = stage.map_spec->item_binding;
            m["inputs"] = stringMapToJson(stage.map_spec->inputs);
            nlohmann::json body = nlohmann::json::array();
            for (const auto& s : stage.map_spec->body) body.push_back(stageToJson(s));
            m["body"] = body;
            m["collect"] = stage.map_spec->collect;
            m["on_error"] = stage.map_spec->on_error;
            j["map"] = m;
            break;
        }
        case StageKind::Repeat: {
            nlohmann::json r;
            r["count"] = stage.repeat_spec->count;
            r["inputs"] = stringMapToJson(stage.repeat_spec->inputs);
            r["carry_names"] = stage.repeat_spec->carry_names;
            nlohmann::json body = nlohmann::json::array();
            for (const auto& s : stage.repeat_spec->body) body.push_back(stageToJson(s));
            r["body"] = body;
            if (stage.repeat_spec->index_binding.has_value()) {
                r["index_binding"] = *stage.repeat_spec->index_binding;
            }
            j["repeat"] = r;
            break;
        }
        case StageKind::Const: {
            nlohmann::json c;
            if (stage.const_spec->tensor_value.has_value()) {
                const auto& t = *stage.const_spec->tensor_value;
                c["datatype"] = tensorDataTypeToString(t.dtype);
                c["shape"] = t.shape;
                // Byte payload intentionally omitted — see parseConstStage().
            } else {
                c = stage.const_spec->json_value;
            }
            j["const"] = c;
            break;
        }
    }

    return j;
}

} // namespace

nlohmann::json PipelineSpecJson::toJson(const PipelineSpec& spec) {
    nlohmann::json j;
    j["name"] = spec.name;
    j["inputs"] = spec.inputs;
    nlohmann::json stages = nlohmann::json::array();
    for (const auto& s : spec.stages) stages.push_back(stageToJson(s));
    j["stages"] = stages;
    j["outputs"] = spec.outputs;
    return j;
}

PipelineInputs PipelineSpecJson::parseInputs(const nlohmann::json& doc) {
    PipelineInputs inputs;
    if (!doc.is_object()) {
        throw PipelineSpecError("pipeline inputs: expected a JSON object");
    }
    for (auto it = doc.begin(); it != doc.end(); ++it) {
        if (looksLikeTensorJson(it.value())) {
            OutputTensor tensor;
            tensor.name = it.key();
            tensor.dtype = tensorDataTypeFromString(it.value().at("datatype").get<std::string>());
            for (const auto& d : it.value().at("shape")) tensor.shape.push_back(d.get<int64_t>());

            decodeTensorDataArray(tensor, it.value().at("data"));
            inputs.tensor_values[it.key()] = std::move(tensor);
        } else {
            inputs.json_values[it.key()] = it.value();
        }
    }
    return inputs;
}

nlohmann::json PipelineSpecJson::toJson(const PipelineResponse& response) {
    nlohmann::json j = nlohmann::json::object();
    for (const auto& [k, v] : response.json_outputs) {
        j[k] = v;
    }
    for (const auto& [k, v] : response.tensor_outputs) {
        nlohmann::json t;
        t["datatype"] = tensorDataTypeToString(v.dtype);
        t["shape"] = v.shape;
        t["data"] = encodeTensorDataArray(v);
        j[k] = t;
    }
    if (!response.trace.empty()) {
        nlohmann::json trace = nlohmann::json::array();
        for (const auto& st : response.trace) {
            trace.push_back({
                {"stage_id", st.stage_id},
                {"latency_ms", st.latency_ms},
                {"skipped", st.skipped},
                {"error", st.error},
            });
        }
        j["_trace"] = trace;
    }
    return j;
}

} // namespace qai_forge::pipelines
