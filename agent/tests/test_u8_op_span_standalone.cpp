// 本编译单元刻意仅包含轻量头 petit/common/runtime/op_span.hpp，
// 用于在编译期严格证明 op_span.hpp 不依赖 op_tracer.hpp、json_lite.hpp 或 <vector> 等重头即可独立编译并运行。
#include "petit/common/runtime/op_span.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace petit::u8_test {

// 编译期验证：未包含 op_tracer.hpp 时 PETIT_OP_SPAN 与枚举原语均可用且无重头依赖。
static_assert(petit::common::kOpCategoryCount == 18u, "OpCategory count must remain 18");
static_assert(petit::common::op_category_name(petit::common::OpCategory::Round) == "round");
static_assert(petit::common::op_category_name(petit::common::OpCategory::Inference) == "inference");
static_assert(petit::common::op_category_name(petit::common::OpCategory::ModelLoad) == "model_load");
static_assert(petit::common::op_category_name(petit::common::OpCategory::Action) == "action");
static_assert(petit::common::op_category_name(petit::common::OpCategory::Other) == "other");
static_assert(petit::common::is_stage_sync_op_category(petit::common::OpCategory::Action));
static_assert(!petit::common::is_stage_sync_op_category(petit::common::OpCategory::Inference));

std::size_t standalone_op_category_count() noexcept {
    return petit::common::kOpCategoryCount;
}

std::string_view standalone_op_category_name(std::uint8_t raw_index) noexcept {
    return petit::common::op_category_name(static_cast<petit::common::OpCategory>(raw_index));
}

bool standalone_run_op_span_probe(bool mark_err) noexcept {
    PETIT_OP_SPAN(petit::common::OpCategory::Action, "u8_standalone_action");
    bool inner_active = false;
    {
        petit::common::ScopedOpSpan infer_span(petit::common::OpCategory::Inference, "u8_standalone_infer");
        infer_span.set_inference_meta("cpu", /*is_cold=*/true);
        if (mark_err) {
            infer_span.mark_error();
        }
        inner_active = infer_span.active();
    }
    return inner_active;
}

} // namespace petit::u8_test
