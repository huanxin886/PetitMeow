#pragma once

#include <string>
#include <string_view>

#include "petit/json_lite.hpp"

namespace petit::common::detail {

// CONFIG_ACK 语义子集递归脱敏：与 Kotlin PiPipelineDeepMerger.sanitizeSensitiveSemanticFields 1:1 对齐
// （depth 从 1 起算，因根节点对象已占第 0 层；仅对敏感键清洗，不改写非敏感自由文本以保证 semanticHash 一致）。
JsonValue sanitize_config_ack_field(std::string_view key, const JsonValue& value);

// 对 METRIC / TASK_RESULT / CONFIG_ACK 原始 JSON 文本按需解析清洗，无敏感特征时零解析开销直通。
std::string sanitize_json_payload_text(std::string_view json_payload);

} // namespace petit::common::detail
