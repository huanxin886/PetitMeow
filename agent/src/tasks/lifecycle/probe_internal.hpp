#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/probe_runner.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/types.hpp"

namespace petit {
struct CoastalAiBundle;
} // namespace petit

namespace petit::probe_detail {

struct LoadedImage {
    Image img;
    std::filesystem::path resolved_path;
};

double round_digits(double v, int digits);
ProbeResponse make_error(int exit_code, const char* error_code, std::string message);
JsonValue make_point_arr(int x, int y);
JsonValue make_rect_arr(const Rect& r);

// 统一通过 common::Logger 输出探针诊断信息（默认写 stderr，严禁污染 --probe stdout JSON 协议）。
void log_probe_coastal_ai_diag(const CoastalAiBundle& bundle,
                               const std::vector<std::string>& ai_warnings,
                               bool log_bundle_status = true);

CoordMapper build_mapper(int width, int height, const ResourceResolver& resolver, const ProbeOptions& opts);
std::optional<ProbeResponse> require_string_field(const JsonValue& req,
                                                  std::string_view key,
                                                  std::string& out);
std::optional<ProbeResponse> load_png_checked(std::string_view raw_path,
                                              const char* field_name,
                                              bool allow_resolver_image,
                                              const ResourceResolver& resolver,
                                              LoadedImage& out);

ProbeResponse handle_inspect_water_vision(const JsonValue& req,
                                          const ResourceResolver& resolver,
                                          const ProbeOptions& opts);
ProbeResponse handle_detect_incoming_call(const JsonValue& req,
                                          const ResourceResolver& resolver,
                                          const ProbeOptions& opts);
ProbeResponse handle_detect_game_state(const JsonValue& req,
                                       const ResourceResolver& resolver,
                                       const ProbeOptions& opts);

} // namespace petit::probe_detail
