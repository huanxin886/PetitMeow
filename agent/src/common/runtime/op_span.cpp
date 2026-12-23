#include "petit/common/runtime/op_tracer.hpp"

namespace petit::common {

ScopedOpSpan::ScopedOpSpan(OpCategory cat, std::string_view tag) noexcept
    : ScopedOpSpan(current_op_tracer(), cat, tag) {}

ScopedOpSpan::ScopedOpSpan(OperationTracer* tracer, OpCategory cat, std::string_view tag) noexcept
    : tracer_(tracer) {
    if (tracer_ != nullptr && tracer_->enabled()) {
        handle_ = tracer_->begin_span(cat, tag);
        if (handle_.active && is_stage_sync_op_category(cat)) {
            const std::string_view stage_sv = tracer_->span_tag_view(handle_);
            if (!stage_sv.empty()) {
                LogContextSnapshot next = current_log_context();
                next.op_stage = stage_sv;
                log_stage_pushed_ = detail::push_log_context(next);
            }
        }
    }
}

ScopedOpSpan::~ScopedOpSpan() noexcept {
    if (log_stage_pushed_) {
        detail::pop_log_context();
    }
    if (handle_.active && tracer_ != nullptr) {
        tracer_->end_span(handle_);
    }
}

void ScopedOpSpan::mark_error() noexcept {
    if (handle_.active && tracer_ != nullptr) {
        tracer_->mark_span_error(handle_);
    }
}

void ScopedOpSpan::set_inference_meta(std::string_view ep, bool is_cold) noexcept {
    if (handle_.active && tracer_ != nullptr) {
        tracer_->set_span_inference_meta(handle_, ep, is_cold);
    }
}

std::string_view ScopedOpSpan::stage() const noexcept {
    return (handle_.active && tracer_ != nullptr) ? tracer_->span_tag_view(handle_) : std::string_view{};
}

} // namespace petit::common
