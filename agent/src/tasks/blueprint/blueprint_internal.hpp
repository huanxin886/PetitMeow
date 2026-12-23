#pragma once

#include <string>
#include <utility>

#include "petit/blueprint/world_grid_transform.hpp"
#include "petit/common/json/json_extract.hpp"
#include "petit/json_lite.hpp"

namespace petit::blueprint::detail {

// 从 manifest 的 world_grid JSON 对象统一解析 7 个栅格标定字段（严守 petit_blueprint_b0 纯 L0 隔离）。
inline WorldGridSpec parse_world_grid_json(const JsonValue& wg, std::string coordinate_version) {
    WorldGridSpec spec{};
    spec.coordinate_version = std::move(coordinate_version);
    spec.gx_min = common::json_int(wg, "gx_min", spec.gx_min);
    spec.gz_min = common::json_int(wg, "gz_min", spec.gz_min);
    spec.width = common::json_int(wg, "width", spec.width);
    spec.height = common::json_int(wg, "height", spec.height);
    spec.origin_gx = common::json_double(wg, "origin_gx", spec.origin_gx);
    spec.origin_gz = common::json_double(wg, "origin_gz", spec.origin_gz);
    spec.meters_per_cell = common::json_double(wg, "meters_per_cell", spec.meters_per_cell);
    return spec;
}

} // namespace petit::blueprint::detail
