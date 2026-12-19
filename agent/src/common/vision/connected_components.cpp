#include "petit/common/vision/connected_components.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace petit::common {

std::vector<ConnectedComponent> find_connected_components(
    const GrayView& binary_mask,
    Connectivity conn,
    std::vector<std::int32_t>* out_labels) {
    std::vector<ConnectedComponent> result;
    if (binary_mask.empty()) {
        if (out_labels != nullptr) {
            out_labels->clear();
        }
        return result;
    }

    const int w = binary_mask.width;
    const int h = binary_mask.height;
    const std::size_t total = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    std::vector<std::int32_t> local_labels;
    std::vector<std::int32_t>& labels = (out_labels != nullptr) ? *out_labels : local_labels;
    labels.assign(total, 0);

    std::vector<std::pair<int, int>> queue;
    queue.reserve(256);

    static constexpr int kDx4[4] = {0, -1, 1, 0};
    static constexpr int kDy4[4] = {-1, 0, 0, 1};
    static constexpr int kDx8[8] = {-1, 0, 1, -1, 1, -1, 0, 1};
    static constexpr int kDy8[8] = {-1, -1, -1, 0, 0, 1, 1, 1};

    const int dir_count = (conn == Connectivity::Four) ? 4 : 8;
    const int* dx = (conn == Connectivity::Four) ? kDx4 : kDx8;
    const int* dy = (conn == Connectivity::Four) ? kDy4 : kDy8;

    std::int32_t next_label = 0;
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = binary_mask.row(y);
        for (int x = 0; x < w; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                                    static_cast<std::size_t>(x);
            if (row[x] == 0 || labels[idx] != 0) {
                continue;
            }
            const std::int32_t cur_label = ++next_label;
            labels[idx] = cur_label;
            queue.clear();
            queue.emplace_back(x, y);

            int min_x = x;
            int max_x = x;
            int min_y = y;
            int max_y = y;
            std::int64_t sum_x = 0;
            std::int64_t sum_y = 0;
            int area = 0;

            for (std::size_t head = 0; head < queue.size(); ++head) {
                const auto [px, py] = queue[head];
                ++area;
                sum_x += px;
                sum_y += py;
                min_x = std::min(min_x, px);
                max_x = std::max(max_x, px);
                min_y = std::min(min_y, py);
                max_y = std::max(max_y, py);
                for (int d = 0; d < dir_count; ++d) {
                    const int nx = px + dx[d];
                    const int ny = py + dy[d];
                    if (nx < 0 || ny < 0 || nx >= w || ny >= h) {
                        continue;
                    }
                    const std::size_t nidx = static_cast<std::size_t>(ny) * static_cast<std::size_t>(w) +
                                             static_cast<std::size_t>(nx);
                    if (labels[nidx] == 0 && binary_mask.row(ny)[nx] != 0) {
                        labels[nidx] = cur_label;
                        queue.emplace_back(nx, ny);
                    }
                }
            }

            const double inv_area = (area > 0) ? (1.0 / static_cast<double>(area)) : 0.0;
            result.push_back(ConnectedComponent{
                min_x,
                min_y,
                max_x - min_x + 1,
                max_y - min_y + 1,
                area,
                static_cast<double>(sum_x) * inv_area,
                static_cast<double>(sum_y) * inv_area,
            });
        }
    }
    return result;
}

} // namespace petit::common
