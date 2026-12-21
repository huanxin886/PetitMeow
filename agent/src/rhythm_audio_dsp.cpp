#include "petit/rhythm_audio.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <numeric>

namespace petit {

namespace {

constexpr double kPi = 3.14159265358979323846;

std::size_t next_pow2(std::size_t n) {
    std::size_t p = 1;
    while (p < n) p <<= 1;
    return p;
}

void fft_inplace(std::vector<std::complex<double>>& a, bool inverse) {
    const std::size_t n = a.size();
    if (n <= 1) return;
    for (std::size_t i = 1, j = 0; i < n; ++i) {
        std::size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap(a[i], a[j]);
    }
    for (std::size_t len = 2; len <= n; len <<= 1) {
        const double ang = (inverse ? 2.0 : -2.0) * kPi / static_cast<double>(len);
        const std::complex<double> wlen(std::cos(ang), std::sin(ang));
        for (std::size_t i = 0; i < n; i += len) {
            std::complex<double> w(1.0, 0.0);
            const std::size_t half = len >> 1;
            for (std::size_t j = 0; j < half; ++j) {
                const auto u = a[i + j];
                const auto v = a[i + j + half] * w;
                a[i + j] = u + v;
                a[i + j + half] = u - v;
                w *= wlen;
            }
        }
    }
    if (inverse) {
        const double inv_n = 1.0 / static_cast<double>(n);
        for (auto& x : a) x *= inv_n;
    }
}

std::vector<std::complex<double>> rfft_vec(const double* x, std::size_t len, std::size_t nfft) {
    std::vector<std::complex<double>> buf(nfft, std::complex<double>(0.0, 0.0));
    const std::size_t copy_n = std::min(len, nfft);
    for (std::size_t i = 0; i < copy_n; ++i) {
        buf[i] = std::complex<double>(x[i], 0.0);
    }
    fft_inplace(buf, false);
    buf.resize(nfft / 2 + 1);
    return buf;
}

std::vector<double> irfft_vec(const std::vector<std::complex<double>>& spec, std::size_t nfft) {
    std::vector<std::complex<double>> buf(nfft, std::complex<double>(0.0, 0.0));
    const std::size_t half = nfft / 2;
    const std::size_t limit = std::min(spec.size(), half + 1);
    for (std::size_t i = 0; i < limit; ++i) {
        buf[i] = spec[i];
    }
    for (std::size_t i = 1; i < half; ++i) {
        buf[nfft - i] = std::conj(buf[i]);
    }
    fft_inplace(buf, true);
    std::vector<double> out(nfft, 0.0);
    for (std::size_t i = 0; i < nfft; ++i) {
        out[i] = buf[i].real();
    }
    return out;
}

// ---------------------------------------------------------------------------
// NumPy .npy (v1.0 / v2.0) 二进制加载器（支持 <f8 / <f4, C-order 1D/2D）
// ---------------------------------------------------------------------------
struct ParsedNpy {
    std::vector<std::size_t> shape;
    std::vector<double> values;
};

Result<ParsedNpy> load_npy_raw(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        return Result<ParsedNpy>::failure("无法打开 npy 文件: " + path.string());
    }
    unsigned char magic[8] = {};
    ifs.read(reinterpret_cast<char*>(magic), 8);
    if (ifs.gcount() != 8 || magic[0] != 0x93 || std::memcmp(magic + 1, "NUMPY", 5) != 0) {
        return Result<ParsedNpy>::failure("无效 npy 魔数: " + path.string());
    }
    const unsigned char major = magic[6];
    std::uint32_t header_len = 0;
    if (major == 1) {
        unsigned char b[2] = {};
        ifs.read(reinterpret_cast<char*>(b), 2);
        if (ifs.gcount() != 2) return Result<ParsedNpy>::failure("npy v1 头部截断");
        header_len = static_cast<std::uint32_t>(b[0]) | (static_cast<std::uint32_t>(b[1]) << 8);
    } else if (major == 2 || major == 3) {
        unsigned char b[4] = {};
        ifs.read(reinterpret_cast<char*>(b), 4);
        if (ifs.gcount() != 4) return Result<ParsedNpy>::failure("npy v2 头部截断");
        header_len = static_cast<std::uint32_t>(b[0]) | (static_cast<std::uint32_t>(b[1]) << 8) |
                     (static_cast<std::uint32_t>(b[2]) << 16) | (static_cast<std::uint32_t>(b[3]) << 24);
    } else {
        return Result<ParsedNpy>::failure("不支持的 npy 版本");
    }
    if (header_len == 0 || header_len > 65536) {
        return Result<ParsedNpy>::failure("npy 头部长度异常");
    }
    std::string header(header_len, '\0');
    ifs.read(header.data(), static_cast<std::streamsize>(header_len));
    if (static_cast<std::size_t>(ifs.gcount()) != header_len) {
        return Result<ParsedNpy>::failure("npy 头部读取失败");
    }

    bool is_f64 = false;
    bool is_f32 = false;
    if (header.find("'<f8'") != std::string::npos || header.find("\"<f8\"") != std::string::npos ||
        header.find("'float64'") != std::string::npos) {
        is_f64 = true;
    } else if (header.find("'<f4'") != std::string::npos || header.find("\"<f4\"") != std::string::npos ||
               header.find("'float32'") != std::string::npos) {
        is_f32 = true;
    } else {
        return Result<ParsedNpy>::failure("仅支持 <f8 / <f4 浮点 npy: " + path.string());
    }
    if (header.find("'fortran_order': True") != std::string::npos) {
        return Result<ParsedNpy>::failure("不支持 Fortran-order npy");
    }

    const std::size_t shape_pos = header.find("'shape'");
    if (shape_pos == std::string::npos) {
        return Result<ParsedNpy>::failure("npy 缺少 shape 字段");
    }
    const std::size_t lp = header.find('(', shape_pos);
    const std::size_t rp = header.find(')', lp);
    if (lp == std::string::npos || rp == std::string::npos || rp <= lp) {
        return Result<ParsedNpy>::failure("npy shape 格式无效");
    }
    ParsedNpy out;
    std::string tuple_str = header.substr(lp + 1, rp - lp - 1);
    std::size_t pos = 0;
    while (pos < tuple_str.size()) {
        while (pos < tuple_str.size() && (tuple_str[pos] == ' ' || tuple_str[pos] == ',')) ++pos;
        if (pos >= tuple_str.size()) break;
        std::size_t end = pos;
        while (end < tuple_str.size() && tuple_str[end] >= '0' && tuple_str[end] <= '9') ++end;
        if (end == pos) break;
        out.shape.push_back(static_cast<std::size_t>(std::stoull(tuple_str.substr(pos, end - pos))));
        pos = end;
    }
    if (out.shape.empty()) {
        return Result<ParsedNpy>::failure("npy shape 为空");
    }
    std::size_t total = 1;
    for (std::size_t d : out.shape) {
        if (d == 0 || total > (1u << 26) / d) {
            return Result<ParsedNpy>::failure("npy 尺寸越界");
        }
        total *= d;
    }

    out.values.resize(total);
    if (is_f64) {
        ifs.read(reinterpret_cast<char*>(out.values.data()),
                 static_cast<std::streamsize>(total * sizeof(double)));
        if (static_cast<std::size_t>(ifs.gcount()) != total * sizeof(double)) {
            return Result<ParsedNpy>::failure("npy float64 数据截断");
        }
    } else if (is_f32) {
        std::vector<float> tmp(total);
        ifs.read(reinterpret_cast<char*>(tmp.data()),
                 static_cast<std::streamsize>(total * sizeof(float)));
        if (static_cast<std::size_t>(ifs.gcount()) != total * sizeof(float)) {
            return Result<ParsedNpy>::failure("npy float32 数据截断");
        }
        for (std::size_t i = 0; i < total; ++i) {
            out.values[i] = static_cast<double>(tmp[i]);
        }
    }
    return Result<ParsedNpy>::success(std::move(out));
}

std::vector<double> normalize_unit_zero_mean(std::vector<double> v, std::size_t max_len = 0) {
    if (max_len > 0 && v.size() > max_len) {
        v.resize(max_len);
    }
    if (v.empty()) return {};
    double mean = 0.0;
    for (double x : v) mean += x;
    mean /= static_cast<double>(v.size());
    double energy = 0.0;
    for (double& x : v) {
        x -= mean;
        energy += x * x;
    }
    const double norm = std::sqrt(energy);
    if (norm <= 1e-9) return {};
    const double inv = 1.0 / norm;
    for (double& x : v) x *= inv;
    return v;
}

double bessel_i0(double x) {
    double sum = 1.0;
    double term = 1.0;
    const double half_x = 0.5 * x;
    for (int k = 1; k <= 25; ++k) {
        term *= (half_x / static_cast<double>(k)) * (half_x / static_cast<double>(k));
        sum += term;
        if (term < 1e-15 * sum) break;
    }
    return sum;
}

double median_small(std::vector<double>& buf) {
    const std::size_t n = buf.size();
    if (n == 0) return 0.0;
    const std::size_t mid = n / 2;
    std::nth_element(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(mid), buf.end());
    return buf[mid];
}

// 计算窗口尾端 kRhythmHop 个长度为 length 的子窗口能量平方根（对齐 _newest_root_energy）。
std::vector<double> newest_root_energy(const std::deque<double>& sig_hist,
                                       std::size_t win_len,
                                       std::size_t length) {
    std::vector<double> out(kRhythmHop, 1e-6);
    if (sig_hist.size() < win_len || length == 0 || length + kRhythmHop - 1 > win_len) {
        return out;
    }
    const std::size_t base = sig_hist.size() - win_len;
    const std::size_t j0 = win_len - length - kRhythmHop + 1;

    double core = 0.0;
    for (std::size_t i = j0 + kRhythmHop - 1; i < j0 + length; ++i) {
        const double v = sig_hist[base + i];
        core += v * v;
    }
    std::vector<double> energy(kRhythmHop, core);

    double head_acc = 0.0;
    for (std::size_t step = 0; step + 1 < kRhythmHop; ++step) {
        const std::size_t idx = j0 + (kRhythmHop - 2 - step);
        const double v = sig_hist[base + idx];
        head_acc += v * v;
        energy[kRhythmHop - 2 - step] += head_acc;
    }

    double tail_acc = 0.0;
    for (std::size_t step = 0; step + 1 < kRhythmHop; ++step) {
        const std::size_t idx = j0 + length + step;
        const double v = sig_hist[base + idx];
        tail_acc += v * v;
        energy[step + 1] += tail_acc;
    }

    for (std::size_t i = 0; i < kRhythmHop; ++i) {
        out[i] = std::sqrt(std::max(energy[i], 1e-12));
    }
    return out;
}

}  // namespace

// ============================================================================
// 公共 DSP API
// ============================================================================

Result<std::vector<double>> load_npy_1d(const std::filesystem::path& path) {
    auto r = load_npy_raw(path);
    if (!r.ok()) return Result<std::vector<double>>::failure(r.error);
    if (r.value.shape.size() != 1) {
        return Result<std::vector<double>>::failure("期望 1D npy: " + path.string());
    }
    return Result<std::vector<double>>::success(std::move(r.value.values));
}

Result<NpyMatrix> load_npy_2d(const std::filesystem::path& path) {
    auto r = load_npy_raw(path);
    if (!r.ok()) return Result<NpyMatrix>::failure(r.error);
    if (r.value.shape.size() != 2) {
        return Result<NpyMatrix>::failure("期望 2D npy: " + path.string());
    }
    NpyMatrix m;
    m.rows = r.value.shape[0];
    m.cols = r.value.shape[1];
    m.data = std::move(r.value.values);
    return Result<NpyMatrix>::success(std::move(m));
}

std::vector<double> butter_bandpass_ir(int order, double low_hz, double high_hz, double fs_hz) {
    if (order <= 0 || low_hz <= 0.0 || high_hz <= low_hz || high_hz >= 0.5 * fs_hz) {
        return {1.0};
    }
    // 对齐 rhythm_dsp.py::butter_zpk + butter_impulse_response
    std::vector<std::complex<double>> lp_poles;
    lp_poles.reserve(static_cast<std::size_t>(order));
    for (int m = -order + 1; m < order; m += 2) {
        const double ang = kPi * static_cast<double>(m) / static_cast<double>(2 * order);
        lp_poles.emplace_back(-std::cos(ang), -std::sin(ang));
    }
    const double wn0 = 2.0 * low_hz / fs_hz;
    const double wn1 = 2.0 * high_hz / fs_hz;
    const double w0 = 4.0 * std::tan(kPi * wn0 / 2.0);
    const double w1 = 4.0 * std::tan(kPi * wn1 / 2.0);
    const double bw = w1 - w0;
    const double wo = std::sqrt(w0 * w1);

    std::vector<std::complex<double>> bp_poles;
    bp_poles.reserve(static_cast<std::size_t>(2 * order));
    for (const auto& p : lp_poles) {
        const auto p_lp = p * (bw * 0.5);
        const auto root = std::sqrt(p_lp * p_lp - std::complex<double>(wo * wo, 0.0));
        bp_poles.push_back(p_lp + root);
        bp_poles.push_back(p_lp - root);
    }
    std::vector<std::complex<double>> bp_zeros(static_cast<std::size_t>(order), std::complex<double>(0.0, 0.0));
    const double gain_s = std::pow(bw, static_cast<double>(order));

    // 双线性变换 (fs = 2 -> fs2 = 4)
    constexpr double fs2 = 4.0;
    std::vector<std::complex<double>> z_dig;
    z_dig.reserve(bp_poles.size());
    for (const auto& z : bp_zeros) {
        z_dig.push_back((fs2 + z) / (fs2 - z));
    }
    while (z_dig.size() < bp_poles.size()) {
        z_dig.emplace_back(-1.0, 0.0);
    }
    std::vector<std::complex<double>> p_dig;
    p_dig.reserve(bp_poles.size());
    for (const auto& p : bp_poles) {
        p_dig.push_back((fs2 + p) / (fs2 - p));
    }

    std::complex<double> prod_num(1.0, 0.0);
    std::complex<double> prod_den(1.0, 0.0);
    for (const auto& z : bp_zeros) prod_num *= (fs2 - z);
    for (const auto& p : bp_poles) prod_den *= (fs2 - p);
    const double k_dig = gain_s * (prod_num / prod_den).real();

    constexpr std::size_t kGrid = 1u << 15;  // 32768 点足以无混叠采样 4 阶 300-6000Hz 脉冲响应
    std::vector<std::complex<double>> resp(kGrid / 2 + 1);
    for (std::size_t i = 0; i <= kGrid / 2; ++i) {
        const double theta = 2.0 * kPi * static_cast<double>(i) / static_cast<double>(kGrid);
        const std::complex<double> ejw(std::cos(theta), std::sin(theta));
        std::complex<double> num(k_dig, 0.0);
        std::complex<double> den(1.0, 0.0);
        for (const auto& z : z_dig) num *= (ejw - z);
        for (const auto& p : p_dig) den *= (ejw - p);
        resp[i] = num / den;
    }
    std::vector<double> h = irfft_vec(resp, kGrid);
    double peak = 0.0;
    for (double v : h) peak = std::max(peak, std::abs(v));
    if (peak <= 0.0) return {1.0};
    const double thr = 1e-13 * peak;
    std::size_t last_sig = 0;
    for (std::size_t i = 0; i < kGrid / 4; ++i) {
        if (std::abs(h[i]) > thr) last_sig = i;
    }
    const std::size_t keep = std::min(kGrid / 4, static_cast<std::size_t>(std::ceil(static_cast<double>(last_sig + 1) * 1.25)));
    h.resize(std::max<std::size_t>(1, keep));
    return h;
}

BlockCorrelator::BlockCorrelator(const std::vector<std::vector<double>>& templates,
                                 std::size_t block_size)
    : block_size_(block_size) {
    if (block_size_ == 0 || templates.empty()) return;
    nfft_ = next_pow2(2 * block_size_);
    std::size_t max_len = 0;
    for (const auto& t : templates) max_len = std::max(max_len, t.size());
    if (max_len == 0) {
        block_size_ = 0;
        return;
    }
    num_parts_ = (max_len + block_size_ - 1) / block_size_;
    tpl_spectra_.resize(templates.size());

    std::vector<double> part_buf(block_size_, 0.0);
    for (std::size_t ti = 0; ti < templates.size(); ++ti) {
        const auto& tpl = templates[ti];
        const std::size_t L = tpl.size();
        const std::size_t parts = (L + block_size_ - 1) / block_size_;
        tpl_spectra_[ti].resize(parts);
        for (std::size_t p = 0; p < parts; ++p) {
            std::fill(part_buf.begin(), part_buf.end(), 0.0);
            for (std::size_t j = 0; j < block_size_; ++j) {
                const std::size_t rev_idx = p * block_size_ + j;
                if (rev_idx < L) {
                    part_buf[j] = tpl[L - 1 - rev_idx];
                }
            }
            tpl_spectra_[ti][p] = rfft_vec(part_buf.data(), block_size_, nfft_);
        }
    }
    reset();
}

void BlockCorrelator::reset() {
    prev_block_.assign(block_size_, 0.0);
    ring_fft_.assign(num_parts_, std::vector<std::complex<double>>(nfft_ / 2 + 1, {0.0, 0.0}));
    ring_head_ = 0;
}

std::vector<std::vector<double>> BlockCorrelator::process(const double* block, std::size_t count) {
    std::vector<std::vector<double>> out(tpl_spectra_.size());
    if (!ready() || !block || count != block_size_) return out;

    std::vector<double> buf(2 * block_size_, 0.0);
    std::copy(prev_block_.begin(), prev_block_.end(), buf.begin());
    std::copy(block, block + block_size_, buf.begin() + static_cast<std::ptrdiff_t>(block_size_));
    std::copy(block, block + block_size_, prev_block_.begin());

    ring_fft_[ring_head_] = rfft_vec(buf.data(), buf.size(), nfft_);
    const std::size_t bins = nfft_ / 2 + 1;
    std::vector<std::complex<double>> acc(bins);

    for (std::size_t ti = 0; ti < tpl_spectra_.size(); ++ti) {
        std::fill(acc.begin(), acc.end(), std::complex<double>(0.0, 0.0));
        const auto& parts = tpl_spectra_[ti];
        for (std::size_t p = 0; p < parts.size(); ++p) {
            const std::size_t ridx = (ring_head_ + num_parts_ - p) % num_parts_;
            const auto& xf = ring_fft_[ridx];
            const auto& hf = parts[p];
            for (std::size_t k = 0; k < bins; ++k) {
                acc[k] += xf[k] * hf[k];
            }
        }
        std::vector<double> y = irfft_vec(acc, nfft_);
        out[ti].assign(y.begin() + static_cast<std::ptrdiff_t>(block_size_),
                       y.begin() + static_cast<std::ptrdiff_t>(2 * block_size_));
    }

    ring_head_ = (ring_head_ + 1) % num_parts_;
    return out;
}

std::vector<double> fir_filter_offline(const std::vector<double>& signal, const std::vector<double>& ir) {
    if (signal.empty() || ir.empty()) return {};
    const std::size_t n = signal.size();
    const std::size_t m = ir.size();
    const std::size_t nfft = next_pow2(n + m - 1);
    auto sf = rfft_vec(signal.data(), n, nfft);
    auto hf = rfft_vec(ir.data(), m, nfft);
    for (std::size_t i = 0; i < sf.size(); ++i) sf[i] *= hf[i];
    std::vector<double> y = irfft_vec(sf, nfft);
    y.resize(n);
    return y;
}

std::vector<double> ncc_valid(const std::vector<double>& signal, const std::vector<double>& unit_tpl) {
    const std::size_t n = signal.size();
    const std::size_t m = unit_tpl.size();
    if (m == 0 || n < m) return {};
    const std::size_t valid_len = n - m + 1;
    const std::size_t nfft = next_pow2(n + m - 1);
    std::vector<double> rev(m);
    for (std::size_t i = 0; i < m; ++i) rev[i] = unit_tpl[m - 1 - i];
    auto sf = rfft_vec(signal.data(), n, nfft);
    auto hf = rfft_vec(rev.data(), m, nfft);
    for (std::size_t i = 0; i < sf.size(); ++i) sf[i] *= hf[i];
    std::vector<double> conv = irfft_vec(sf, nfft);

    std::vector<double> pref(n + 1, 0.0);
    for (std::size_t i = 0; i < n; ++i) {
        pref[i + 1] = pref[i] + signal[i] * signal[i];
    }
    std::vector<double> out(valid_len, 0.0);
    for (std::size_t i = 0; i < valid_len; ++i) {
        const double e = std::max(pref[i + m] - pref[i], 1e-12);
        out[i] = conv[i + m - 1] / std::sqrt(e);
    }
    return out;
}

std::vector<std::size_t> find_peaks_1d(const std::vector<double>& x, double height, std::size_t distance) {
    const std::size_t n = x.size();
    if (n < 3) return {};
    std::vector<std::size_t> cands;
    for (std::size_t i = 1; i + 1 < n; ++i) {
        if (x[i] >= height && x[i] > x[i - 1] && x[i] >= x[i + 1]) {
            cands.push_back(i);
        }
    }
    if (distance <= 1 || cands.size() <= 1) return cands;

    std::vector<std::size_t> order(cands.size());
    std::iota(order.begin(), order.end(), 0);
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        return x[cands[a]] > x[cands[b]];
    });
    std::vector<bool> kept(cands.size(), false);
    std::vector<std::size_t> selected;
    for (std::size_t idx : order) {
        const std::size_t pos = cands[idx];
        bool ok = true;
        for (std::size_t s : selected) {
            const std::size_t diff = pos > s ? (pos - s) : (s - pos);
            if (diff < distance) {
                ok = false;
                break;
            }
        }
        if (ok) {
            kept[idx] = true;
            selected.push_back(pos);
        }
    }
    std::vector<std::size_t> result;
    for (std::size_t i = 0; i < cands.size(); ++i) {
        if (kept[i]) result.push_back(cands[i]);
    }
    return result;
}

std::vector<double> resample_48k_to_22k(const std::vector<double>& x48) {
    if (x48.empty()) return {};
    // 窗函数 Sinc 重采样（Kaiser beta=5.0，抗混叠低通截止于 22050/2 Hz）
    constexpr double kRatio = static_cast<double>(kRhythmHpssSampleRate) / static_cast<double>(kRhythmSampleRate);
    constexpr int kHalfLobes = 12;
    constexpr double kBeta = 5.0;
    const double inv_i0 = 1.0 / bessel_i0(kBeta);
    const std::size_t out_n = static_cast<std::size_t>(std::ceil(static_cast<double>(x48.size()) * kRatio));
    std::vector<double> out(out_n, 0.0);
    const double cutoff = kRatio;  // 0.459375
    const std::size_t n_in = x48.size();

    for (std::size_t j = 0; j < out_n; ++j) {
        const double center = static_cast<double>(j) / kRatio;
        const int i0 = static_cast<int>(std::floor(center)) - kHalfLobes;
        const int i1 = static_cast<int>(std::floor(center)) + kHalfLobes;
        double acc = 0.0;
        double wsum = 0.0;
        for (int i = i0; i <= i1; ++i) {
            const double d = static_cast<double>(i) - center;
            const double r = d / static_cast<double>(kHalfLobes + 1);
            if (std::abs(r) >= 1.0) continue;
            const double win = bessel_i0(kBeta * std::sqrt(1.0 - r * r)) * inv_i0;
            const double xarg = cutoff * d;
            const double sinc = (std::abs(xarg) < 1e-12) ? 1.0 : (std::sin(kPi * xarg) / (kPi * xarg));
            const double w = win * sinc * cutoff;
            wsum += w;
            if (i >= 0 && static_cast<std::size_t>(i) < n_in) {
                acc += x48[static_cast<std::size_t>(i)] * w;
            }
        }
        out[j] = (wsum > 1e-12) ? (acc / wsum) : 0.0;
    }
    return out;
}

std::vector<double> hpss_percussive(const std::vector<double>& x22) {
    constexpr std::size_t kNfft = 2048;
    constexpr std::size_t kHop = 512;
    constexpr int kKernel = 17;
    constexpr int kHalfK = kKernel / 2;
    if (x22.size() < kNfft) return x22;

    std::vector<double> win(kNfft);
    for (std::size_t i = 0; i < kNfft; ++i) {
        win[i] = 0.5 * (1.0 - std::cos(2.0 * kPi * static_cast<double>(i) / static_cast<double>(kNfft)));
    }
    const std::size_t n_frames = (x22.size() - kNfft) / kHop + 1;
    const std::size_t n_bins = kNfft / 2 + 1;
    std::vector<std::vector<std::complex<double>>> stft(n_frames);
    std::vector<double> mag(n_frames * n_bins, 0.0);
    std::vector<double> frame(kNfft);

    for (std::size_t f = 0; f < n_frames; ++f) {
        const std::size_t off = f * kHop;
        for (std::size_t i = 0; i < kNfft; ++i) {
            frame[i] = x22[off + i] * win[i];
        }
        stft[f] = rfft_vec(frame.data(), kNfft, kNfft);
        for (std::size_t b = 0; b < n_bins; ++b) {
            mag[f * n_bins + b] = std::abs(stft[f][b]);
        }
    }

    std::vector<double> harm(n_frames * n_bins, 0.0);
    std::vector<double> perc(n_frames * n_bins, 0.0);
    std::vector<double> med_buf;
    med_buf.reserve(kKernel);

    // 沿时间轴中值滤波 -> 谐波成分
    for (std::size_t b = 0; b < n_bins; ++b) {
        for (std::size_t f = 0; f < n_frames; ++f) {
            med_buf.clear();
            for (int d = -kHalfK; d <= kHalfK; ++d) {
                const int ff = std::clamp(static_cast<int>(f) + d, 0, static_cast<int>(n_frames) - 1);
                med_buf.push_back(mag[static_cast<std::size_t>(ff) * n_bins + b]);
            }
            harm[f * n_bins + b] = median_small(med_buf);
        }
    }
    // 沿频率轴中值滤波 -> 打击乐成分
    for (std::size_t f = 0; f < n_frames; ++f) {
        for (std::size_t b = 0; b < n_bins; ++b) {
            med_buf.clear();
            for (int d = -kHalfK; d <= kHalfK; ++d) {
                const int bb = std::clamp(static_cast<int>(b) + d, 0, static_cast<int>(n_bins) - 1);
                med_buf.push_back(mag[f * n_bins + static_cast<std::size_t>(bb)]);
            }
            perc[f * n_bins + b] = median_small(med_buf);
        }
    }

    // Wiener 软掩码 + ISTFT Overlap-Add
    std::vector<double> out(x22.size(), 0.0);
    std::vector<double> norm(x22.size(), 0.0);
    for (std::size_t f = 0; f < n_frames; ++f) {
        for (std::size_t b = 0; b < n_bins; ++b) {
            const double h = harm[f * n_bins + b];
            const double p = perc[f * n_bins + b];
            const double denom = p * p + h * h + 1e-18;
            const double mask = (p * p) / denom;
            stft[f][b] *= mask;
        }
        std::vector<double> time_frame = irfft_vec(stft[f], kNfft);
        const std::size_t off = f * kHop;
        for (std::size_t i = 0; i < kNfft && off + i < out.size(); ++i) {
            out[off + i] += time_frame[i] * win[i];
            norm[off + i] += win[i] * win[i];
        }
    }
    for (std::size_t i = 0; i < out.size(); ++i) {
        if (norm[i] > 1e-8) out[i] /= norm[i];
    }
    return out;
}

// ============================================================================
// KeyEvidence
// ============================================================================

KeyEvidence::KeyEvidence(double seconds, double bin_s, int rate_hz)
    : bin_s_(bin_s > 1e-6 ? bin_s : kRhythmEvidenceBinS),
      rate_hz_(rate_hz > 0 ? rate_hz : kRhythmSampleRate),
      size_(static_cast<std::size_t>(std::ceil(std::max(0.5, seconds) / bin_s_))) {
    for (auto& b : bins_) b.assign(size_, 0.0f);
    reset();
}

void KeyEvidence::reset() {
    for (int k = 0; k < 3; ++k) {
        final_until_[k] = -1e18;
        newest_[k].reset();
        std::fill(bins_[k].begin(), bins_[k].end(), 0.0f);
    }
}

void KeyEvidence::add(int key_idx, double t0_s, const double* values, std::size_t count) {
    if (key_idx < 0 || key_idx >= 3 || !values || count == 0) return;
    auto& bins = bins_[key_idx];
    const auto first = static_cast<std::int64_t>(std::floor(t0_s / bin_s_));
    const auto last = static_cast<std::int64_t>(
        std::floor((t0_s + static_cast<double>(count - 1) / static_cast<double>(rate_hz_)) / bin_s_));

    auto& newest = newest_[key_idx];
    for (std::int64_t b = first; b <= last; ++b) {
        const double b_lo = static_cast<double>(b) * bin_s_;
        const double b_hi = static_cast<double>(b + 1) * bin_s_;
        const std::size_t j0 = (b == first)
                                   ? 0
                                   : static_cast<std::size_t>(std::clamp<std::int64_t>(
                                         static_cast<std::int64_t>(std::ceil((b_lo - t0_s) * rate_hz_)),
                                         0, static_cast<std::int64_t>(count - 1)));
        const std::size_t j1 = (b == last)
                                   ? count
                                   : static_cast<std::size_t>(std::clamp<std::int64_t>(
                                         static_cast<std::int64_t>(std::ceil((b_hi - t0_s) * rate_hz_)),
                                         static_cast<std::int64_t>(j0 + 1), static_cast<std::int64_t>(count)));
        float mx = 0.0f;
        for (std::size_t j = j0; j < j1; ++j) {
            if (values[j] > mx) mx = static_cast<float>(values[j]);
        }
        const std::size_t slot = static_cast<std::size_t>(
            ((b % static_cast<std::int64_t>(size_)) + static_cast<std::int64_t>(size_)) %
            static_cast<std::int64_t>(size_));
        if (!newest.has_value() || b > *newest) {
            if (newest.has_value()) {
                const std::int64_t clear_lo = std::max(*newest + 1, b - static_cast<std::int64_t>(size_) + 1);
                for (std::int64_t sk = clear_lo; sk < b; ++sk) {
                    const std::size_t s = static_cast<std::size_t>(
                        ((sk % static_cast<std::int64_t>(size_)) + static_cast<std::int64_t>(size_)) %
                        static_cast<std::int64_t>(size_));
                    bins[s] = 0.0f;
                }
            }
            bins[slot] = mx;
            newest = b;
        } else if (b > *newest - static_cast<std::int64_t>(size_) && mx > bins[slot]) {
            bins[slot] = mx;
        }
    }
    final_until_[key_idx] = t0_s + static_cast<double>(count - 1) / static_cast<double>(rate_hz_);
}

double KeyEvidence::final_until(int key_idx) const {
    if (key_idx < 0 || key_idx >= 3) return -1e18;
    return final_until_[key_idx];
}

double KeyEvidence::score(int key_idx, double t_s, double tol_s) const {
    if (key_idx < 0 || key_idx >= 3 || !newest_[key_idx].has_value()) return 0.0;
    const std::int64_t newest = *newest_[key_idx];
    const std::int64_t lo = std::max(static_cast<std::int64_t>(std::floor((t_s - tol_s) / bin_s_)),
                                     newest - static_cast<std::int64_t>(size_) + 1);
    const std::int64_t hi = std::min(static_cast<std::int64_t>(std::floor((t_s + tol_s) / bin_s_)), newest);
    if (hi < lo) return 0.0;
    const auto& bins = bins_[key_idx];
    float best = 0.0f;
    for (std::int64_t b = lo; b <= hi; ++b) {
        const std::size_t slot = static_cast<std::size_t>(
            ((b % static_cast<std::int64_t>(size_)) + static_cast<std::int64_t>(size_)) %
            static_cast<std::int64_t>(size_));
        if (bins[slot] > best) best = bins[slot];
    }
    return static_cast<double>(best);
}

int KeyEvidence::pose_to_key_idx(RhythmPose pose) noexcept {
    if (pose == RhythmPose::A) return 0;
    if (pose == RhythmPose::W) return 1;
    if (pose == RhythmPose::D) return 2;
    return -1;
}

RhythmPose KeyEvidence::key_idx_to_pose(int idx) noexcept {
    if (idx == 0) return RhythmPose::A;
    if (idx == 1) return RhythmPose::W;
    if (idx == 2) return RhythmPose::D;
    return RhythmPose::Idle;
}

double KeyEvidence::key_time_offset(int idx) noexcept {
    if (idx == 0) return kRhythmKeyOffsetA;
    if (idx == 1) return kRhythmKeyOffsetW;
    if (idx == 2) return kRhythmKeyOffsetD;
    return 0.0;
}

double KeyEvidence::key_delta(int idx) noexcept {
    if (idx == 0) return kRhythmDeltaA;
    if (idx == 1) return kRhythmDeltaW;
    if (idx == 2) return kRhythmDeltaD;
    return 0.0;
}

// ============================================================================
// RhythmAudioDetector
// ============================================================================

Result<bool> RhythmAudioDetector::load_from_resolver(const ResourceResolver& resolver) {
    const auto pa = resolver.resolve_audio("rhythm/a.npy");
    if (!pa.has_value()) {
        return Result<bool>::failure("缺少音频模板 audio/rhythm/a.npy");
    }
    return load_from_dir(pa->parent_path());
}

Result<bool> RhythmAudioDetector::load_from_dir(const std::filesystem::path& dir) {
    ready_ = false;
    static constexpr std::array<const char*, 3> kKeyFiles = {"a.npy", "w.npy", "d.npy"};
    for (int i = 0; i < 3; ++i) {
        auto r = load_npy_1d(dir / kKeyFiles[i]);
        if (!r.ok()) return Result<bool>::failure(r.error);
        t48_[i] = normalize_unit_zero_mean(std::move(r.value), kRhythmTemplateLen);
        if (t48_[i].size() != kRhythmTemplateLen) {
            return Result<bool>::failure("节拍键位模板长度不等于 19200");
        }
        auto r22 = resample_48k_to_22k(t48_[i]);
        t22_[i] = normalize_unit_zero_mean(std::move(r22), kRhythmHpssTemplateLen);
    }

    auto rw = load_npy_1d(dir / "whoosh.npy");
    if (!rw.ok()) return Result<bool>::failure(rw.error);
    whoosh_tpl_ = normalize_unit_zero_mean(std::move(rw.value));
    if (whoosh_tpl_.empty() || whoosh_tpl_.size() > kRhythmTemplateLen) {
        return Result<bool>::failure("whoosh 模板尺寸无效");
    }

    if (auto rc = load_npy_1d(dir / "countdown_beep.npy"); rc.ok()) {
        countdown_tpl_ = normalize_unit_zero_mean(std::move(rc.value));
    } else {
        countdown_tpl_.clear();
    }

    ir48_ = butter_bandpass_ir(4, kRhythmBandLowHz, kRhythmBandHighHz, kRhythmSampleRate);
    ir22_ = butter_bandpass_ir(4, kRhythmBandLowHz, kRhythmBandHighHz, kRhythmHpssSampleRate);

    std::vector<double> rev_ir48(ir48_.rbegin(), ir48_.rend());
    band_filter_ = BlockCorrelator({std::move(rev_ir48)}, kRhythmHop);
    correlator_ = BlockCorrelator({t48_[0], t48_[1], t48_[2], whoosh_tpl_}, kRhythmHop);
    whoosh_lags_ = kRhythmWindowLen - whoosh_tpl_.size() + 1;
    ready_ = true;
    reset(kRhythmDefaultBarS);
    return Result<bool>::success(true);
}

void RhythmAudioDetector::reset(double default_bar_s) {
    default_bar_s_ = default_bar_s > 0.2 ? default_bar_s : kRhythmDefaultBarS;
    bar_s_ = default_bar_s_;
    if (ready_) {
        band_filter_.reset();
        correlator_.reset();
    }
    signal_hist_.clear();
    raw_hist_.clear();
    for (auto& q : key_ncc_hist_) q.clear();
    whoosh_ncc_hist_.clear();
    total_signal_samples_ = 0;
    total_raw_samples_ = 0;
    prev_key_.fill({0.0, 0.0});
    prev_whoosh_ = {0.0, 0.0};
    whoosh_peak_s_ = -1e9;
    last_whoosh_s_ = -1e9;
    listen_start_.reset();
    whooshes_.clear();
    notes_.clear();
    for (auto& r : recent_note_t_) r.clear();
    pending_.clear();
    evidence_.reset();
}

std::vector<RhythmAudioNote> RhythmAudioDetector::feed_block(const double* chunk,
                                                             std::size_t count,
                                                             double t_s,
                                                             bool run_review) {
    std::vector<RhythmAudioNote> emitted;
    if (!ready_ || !chunk || count != kRhythmHop) return emitted;

    constexpr std::size_t kRawCap = static_cast<std::size_t>((kRhythmHpssWinS + 1.0) * kRhythmSampleRate);
    for (std::size_t i = 0; i < count; ++i) raw_hist_.push_back(chunk[i]);
    total_raw_samples_ += count;
    while (raw_hist_.size() > kRawCap) raw_hist_.pop_front();

    const auto band_out = band_filter_.process(chunk, count);
    if (band_out.empty() || band_out[0].size() != kRhythmHop) return emitted;
    const auto& y = band_out[0];
    for (double v : y) signal_hist_.push_back(v);
    total_signal_samples_ += count;
    while (signal_hist_.size() > kRhythmWindowLen) signal_hist_.pop_front();

    const auto corr = correlator_.process(y.data(), y.size());
    if (corr.size() < 4) return emitted;

    const auto key_norm = newest_root_energy(signal_hist_, kRhythmWindowLen, kRhythmTemplateLen);
    const auto whoosh_norm = newest_root_energy(signal_hist_, kRhythmWindowLen, whoosh_tpl_.size());

    constexpr std::size_t kKeyLags = kRhythmWindowLen - kRhythmTemplateLen + 1;
    for (int k = 0; k < 3; ++k) {
        for (std::size_t i = 0; i < kRhythmHop; ++i) {
            key_ncc_hist_[k].push_back(corr[k][i] / key_norm[i]);
        }
        while (key_ncc_hist_[k].size() > kKeyLags) key_ncc_hist_[k].pop_front();
    }
    for (std::size_t i = 0; i < kRhythmHop; ++i) {
        whoosh_ncc_hist_.push_back(corr[3][i] / whoosh_norm[i]);
    }
    while (whoosh_ncc_hist_.size() > whoosh_lags_) whoosh_ncc_hist_.pop_front();

    if (total_signal_samples_ >= kRhythmWindowLen && whoosh_ncc_hist_.size() >= whoosh_lags_) {
        const double base_s =
            t_s + (static_cast<double>(kRhythmHop) - static_cast<double>(kRhythmWindowLen)) /
                      static_cast<double>(kRhythmSampleRate);

        // 1. Whoosh 检测
        std::size_t jw = 0;
        double vw = whoosh_ncc_hist_[0];
        for (std::size_t i = 1; i < whoosh_ncc_hist_.size(); ++i) {
            if (whoosh_ncc_hist_[i] > vw) {
                vw = whoosh_ncc_hist_[i];
                jw = i;
            }
        }
        const double t_whoosh = base_s + static_cast<double>(jw) / static_cast<double>(kRhythmSampleRate) + kRhythmWhooshPreS;
        const auto [pw, pt_whoosh] = prev_whoosh_;
        const double whoosh_dur_s = static_cast<double>(whoosh_tpl_.size()) / static_cast<double>(kRhythmSampleRate);
        if (pw >= kRhythmWhooshThr && vw <= pw) {
            if ((pt_whoosh - last_whoosh_s_) > kRhythmWhooshMinGapS &&
                (pt_whoosh - whoosh_peak_s_) > whoosh_dur_s) {
                if (last_whoosh_s_ > 0.0) {
                    const double period = pt_whoosh - last_whoosh_s_;
                    if (period >= 2.5 && period <= 6.5) {
                        bar_s_ = period * 0.5;
                    }
                }
                listen_start_ = pt_whoosh;
                last_whoosh_s_ = pt_whoosh;
                whooshes_.push_back(pt_whoosh);
            }
            whoosh_peak_s_ = pt_whoosh;
        }
        prev_whoosh_ = {vw, t_whoosh};

        // 2. A / W / D 三键检测 + KeyEvidence 池化
        static constexpr std::array<double, 3> kRawAccept = {kRhythmRawAcceptA, kRhythmRawAcceptW, kRhythmRawAcceptD};
        std::vector<double> lag_buf(kKeyLags);
        for (int k = 0; k < 3; ++k) {
            if (key_ncc_hist_[k].size() < kKeyLags) continue;
            for (std::size_t i = 0; i < kKeyLags; ++i) lag_buf[i] = key_ncc_hist_[k][i];
            evidence_.add(k, base_s + kRhythmPreS + KeyEvidence::key_time_offset(k), lag_buf.data(), lag_buf.size());

            std::size_t j = 0;
            double v = lag_buf[0];
            for (std::size_t i = 1; i < kKeyLags; ++i) {
                if (lag_buf[i] > v) {
                    v = lag_buf[i];
                    j = i;
                }
            }
            const double t_ref = base_s + static_cast<double>(j) / static_cast<double>(kRhythmSampleRate) + kRhythmPreS;
            const auto [pv, pt] = prev_key_[k];
            if (pv >= kRhythmRawFloor && v <= pv) {
                if (pv >= kRawAccept[k]) {
                    emit_note(pt, k, pv, false, emitted);
                } else if (hpss_enabled_) {
                    pending_.push_back({pt, k, pv, pt + kRhythmVerifyDelayS});
                }
            }
            prev_key_[k] = {v, t_ref};
        }
    }

    if (run_review) {
        auto rev = service_pending(t_s + static_cast<double>(kRhythmHop) / static_cast<double>(kRhythmSampleRate));
        emitted.insert(emitted.end(), rev.begin(), rev.end());
    }
    return emitted;
}

std::vector<RhythmAudioNote> RhythmAudioDetector::service_pending(double now_s) {
    std::vector<RhythmAudioNote> out;
    if (pending_.empty()) return out;
    std::vector<PendingWeak> ready_items;
    std::vector<PendingWeak> remaining;
    for (const auto& p : pending_) {
        if (now_s >= p.ready_s) ready_items.push_back(p);
        else remaining.push_back(p);
    }
    pending_ = std::move(remaining);

    static constexpr std::array<double, 3> kHpssThr = {kRhythmHpssThrA, kRhythmHpssThrW, kRhythmHpssThrD};
    for (const auto& item : ready_items) {
        const double sc = hpss_score_candidate(item.t_ref_s, item.key_idx, now_s);
        if (sc >= kHpssThr[item.key_idx]) {
            emit_note(item.t_ref_s, item.key_idx, sc, true, out);
        }
    }
    return out;
}

void RhythmAudioDetector::emit_note(double t_ref_s,
                                    int key_idx,
                                    double score,
                                    bool from_hpss,
                                    std::vector<RhythmAudioNote>& out) {
    const double t = t_ref_s + KeyEvidence::key_time_offset(key_idx);
    auto& recent = recent_note_t_[key_idx];
    for (double u : recent) {
        if (std::abs(t - u) < kRhythmNoteMinGapS) return;
    }
    recent.push_back(t);
    while (recent.size() > 8) recent.pop_front();
    RhythmAudioNote note{t, KeyEvidence::key_idx_to_pose(key_idx), score, from_hpss};
    notes_.push_back(note);
    out.push_back(note);
}

double RhythmAudioDetector::hpss_score_candidate(double t_ref_s, int key_idx, double now_s) const {
    const std::size_t need = static_cast<std::size_t>(kRhythmHpssWinS * kRhythmSampleRate);
    if (total_raw_samples_ < need || raw_hist_.size() < need || key_idx < 0 || key_idx >= 3) {
        return -9.0;
    }
    std::vector<double> seg48(need);
    const std::size_t start_off = raw_hist_.size() - need;
    for (std::size_t i = 0; i < need; ++i) seg48[i] = raw_hist_[start_off + i];

    const std::vector<double> seg22 = resample_48k_to_22k(seg48);
    const std::vector<double> perc = fir_filter_offline(hpss_percussive(seg22), ir22_);
    const auto& tpl = t22_[key_idx];
    if (perc.size() < tpl.size()) return -9.0;

    const double start_s = now_s - static_cast<double>(need) / static_cast<double>(kRhythmSampleRate);
    const int exp_idx = static_cast<int>(std::lround(((t_ref_s - kRhythmPreS) - start_s) * kRhythmHpssSampleRate));
    const int margin = static_cast<int>(0.012 * kRhythmHpssSampleRate);
    const int lo = std::max(0, exp_idx - margin);
    const int hi = std::min(static_cast<int>(perc.size() - tpl.size() + 1), exp_idx + margin + 1);
    if (hi <= lo) return -9.0;

    std::vector<double> sub(perc.begin() + lo, perc.begin() + (hi - 1) + static_cast<std::ptrdiff_t>(tpl.size()));
    const auto curve = ncc_valid(sub, tpl);
    if (curve.empty()) return -9.0;
    return *std::max_element(curve.begin(), curve.end());
}

std::vector<std::pair<double, double>> RhythmAudioDetector::detect_countdown_beeps(
    const std::vector<double>& audio48,
    double t0_s,
    double threshold) const {
    std::vector<std::pair<double, double>> out;
    if (!ready_ || countdown_tpl_.empty() || audio48.size() < countdown_tpl_.size()) return out;
    const auto band = fir_filter_offline(audio48, ir48_);
    const auto curve = ncc_valid(band, countdown_tpl_);
    const auto peaks = find_peaks_1d(curve, threshold, static_cast<std::size_t>(0.15 * kRhythmSampleRate));
    out.reserve(peaks.size());
    for (std::size_t p : peaks) {
        const double t = t0_s + static_cast<double>(p) / static_cast<double>(kRhythmSampleRate) + kRhythmWhooshPreS;
        out.emplace_back(t, curve[p]);
    }
    return out;
}

// ============================================================================
// SongCardCue（32 频带对数能量相关）
// ============================================================================

Result<bool> SongCardCue::load_from_resolver(const ResourceResolver& resolver) {
    const auto p = resolver.resolve_audio("rhythm/song_card.npy");
    if (!p.has_value()) {
        return Result<bool>::failure("缺少曲目卡声纹模板 audio/rhythm/song_card.npy");
    }
    return load_from_file(*p);
}

Result<bool> SongCardCue::load_from_file(const std::filesystem::path& path) {
    ready_ = false;
    auto r = load_npy_2d(path);
    if (!r.ok()) return Result<bool>::failure(r.error);
    if (r.value.cols != static_cast<std::size_t>(kSongCardCueBands) || r.value.rows < 2) {
        return Result<bool>::failure("song_card.npy 维度需为 (frames, 32)");
    }
    n_frames_ = r.value.rows;
    tpl_norm_ = std::move(r.value.data);
    // 按列去均值并整体单位归一化
    for (std::size_t b = 0; b < static_cast<std::size_t>(kSongCardCueBands); ++b) {
        double mean = 0.0;
        for (std::size_t f = 0; f < n_frames_; ++f) mean += tpl_norm_[f * kSongCardCueBands + b];
        mean /= static_cast<double>(n_frames_);
        for (std::size_t f = 0; f < n_frames_; ++f) tpl_norm_[f * kSongCardCueBands + b] -= mean;
    }
    double norm2 = 0.0;
    for (double v : tpl_norm_) norm2 += v * v;
    const double norm = std::sqrt(norm2);
    if (norm <= 1e-9) return Result<bool>::failure("song_card.npy 模板平坦无效");
    for (double& v : tpl_norm_) v /= norm;

    window_.resize(kSongCardCueNfft);
    for (int i = 0; i < kSongCardCueNfft; ++i) {
        window_[static_cast<std::size_t>(i)] =
            0.5 * (1.0 - std::cos(2.0 * kPi * static_cast<double>(i) / static_cast<double>(kSongCardCueNfft - 1)));
    }

    const std::size_t n_bins = static_cast<std::size_t>(kSongCardCueNfft / 2 + 1);
    const double log_min = std::log(kSongCardCueFmin);
    const double log_max = std::log(kSongCardCueFmax);
    for (int b = 0; b < kSongCardCueBands; ++b) {
        band_bins_[static_cast<std::size_t>(b)].clear();
        const double f0 = std::exp(log_min + (log_max - log_min) * static_cast<double>(b) / kSongCardCueBands);
        const double f1 = std::exp(log_min + (log_max - log_min) * static_cast<double>(b + 1) / kSongCardCueBands);
        for (std::size_t k = 0; k < n_bins; ++k) {
            const double freq = static_cast<double>(k) * kRhythmSampleRate / static_cast<double>(kSongCardCueNfft);
            if (freq >= f0 && freq < f1) {
                band_bins_[static_cast<std::size_t>(b)].push_back(k);
            }
        }
        if (band_bins_[static_cast<std::size_t>(b)].empty()) {
            const double mid = std::sqrt(f0 * f1);
            const std::size_t best_k = static_cast<std::size_t>(
                std::clamp<long>(std::lround(mid * kSongCardCueNfft / kRhythmSampleRate),
                                 0, static_cast<long>(n_bins - 1)));
            band_bins_[static_cast<std::size_t>(b)].push_back(best_k);
        }
    }

    ready_ = true;
    reset();
    return Result<bool>::success(true);
}

void SongCardCue::reset() {
    samples_.assign(kSongCardCueNfft, 0.0);
    frames_.assign(n_frames_ * kSongCardCueBands, 0.0);
    head_ = 0;
    count_ = 0;
    next_pos_.reset();
    last_cue_s_ = -1e18;
}

std::optional<double> SongCardCue::feed(const double* samples,
                                        std::size_t count,
                                        double block_t_s,
                                        std::int64_t sample_pos,
                                        bool gap) {
    if (!ready_ || !samples || count == 0) return std::nullopt;
    if (gap || !next_pos_.has_value() || sample_pos != *next_pos_) {
        std::fill(samples_.begin(), samples_.end(), 0.0);
        head_ = 0;
        count_ = 0;
    }
    next_pos_ = sample_pos + static_cast<std::int64_t>(count);

    if (count >= static_cast<std::size_t>(kSongCardCueNfft)) {
        std::copy(samples + (count - kSongCardCueNfft), samples + count, samples_.begin());
    } else {
        std::move(samples_.begin() + static_cast<std::ptrdiff_t>(count), samples_.end(), samples_.begin());
        std::copy(samples, samples + count, samples_.end() - static_cast<std::ptrdiff_t>(count));
    }

    std::vector<double> windowed(kSongCardCueNfft);
    for (int i = 0; i < kSongCardCueNfft; ++i) {
        windowed[static_cast<std::size_t>(i)] = samples_[static_cast<std::size_t>(i)] * window_[static_cast<std::size_t>(i)];
    }
    const auto spec = rfft_vec(windowed.data(), kSongCardCueNfft, kSongCardCueNfft);
    for (int b = 0; b < kSongCardCueBands; ++b) {
        double pwr = 0.0;
        for (std::size_t k : band_bins_[static_cast<std::size_t>(b)]) {
            pwr += std::norm(spec[k]);
        }
        frames_[head_ * kSongCardCueBands + static_cast<std::size_t>(b)] =
            10.0 * std::log10(pwr + kSongCardCueFloor);
    }
    head_ = (head_ + 1) % n_frames_;
    count_ = std::min(count_ + 1, n_frames_);

    const double end_s = block_t_s + static_cast<double>(count) / static_cast<double>(kRhythmSampleRate);
    if (count_ < n_frames_ || (end_s - last_cue_s_) < kSongCardCueRefractoryS) {
        return std::nullopt;
    }

    std::vector<double> win(n_frames_ * kSongCardCueBands, 0.0);
    for (std::size_t f = 0; f < n_frames_; ++f) {
        const std::size_t src_f = (head_ + f) % n_frames_;
        std::copy_n(&frames_[src_f * kSongCardCueBands], kSongCardCueBands, &win[f * kSongCardCueBands]);
    }
    for (int b = 0; b < kSongCardCueBands; ++b) {
        double mean = 0.0;
        for (std::size_t f = 0; f < n_frames_; ++f) mean += win[f * kSongCardCueBands + static_cast<std::size_t>(b)];
        mean /= static_cast<double>(n_frames_);
        for (std::size_t f = 0; f < n_frames_; ++f) win[f * kSongCardCueBands + static_cast<std::size_t>(b)] -= mean;
    }
    double var = 0.0;
    double dot = 0.0;
    for (std::size_t i = 0; i < win.size(); ++i) {
        var += win[i] * win[i];
        dot += win[i] * tpl_norm_[i];
    }
    if (var < static_cast<double>(win.size()) * kSongCardCueMinStdDb * kSongCardCueMinStdDb) {
        return std::nullopt;
    }
    const double score = dot / std::sqrt(var);
    if (score < kSongCardCueThr) return std::nullopt;

    last_cue_s_ = end_s;
    return end_s - static_cast<double>(n_frames_ * count) / static_cast<double>(kRhythmSampleRate) + kSongCardCueLeadS;
}

// ============================================================================
// RhythmAudioHub（全局非独占旁路音频分流）
// ============================================================================

void RhythmAudioHub::set_consumer_enabled(bool enabled) {
    consumer_enabled_.store(enabled, std::memory_order_release);
    if (!enabled) {
        std::lock_guard<std::mutex> lk(mu_);
        pending_.clear();
        ring_.clear();
    }
}

void RhythmAudioHub::set_stream_active(bool active, double now_s) {
    std::lock_guard<std::mutex> lk(mu_);
    stream_active_ = active;
    if (!active) {
        pending_.clear();
    } else {
        last_feed_s_ = now_s;
    }
}

void RhythmAudioHub::feed_pcm16(const std::int16_t* samples,
                                std::size_t count,
                                int sample_rate_hz,
                                double now_s) {
    if (!consumer_enabled_.load(std::memory_order_acquire) || !samples || count == 0 || sample_rate_hz <= 0) {
        return;
    }
    std::vector<double> buf(count);
    constexpr double kInv = 1.0 / 32768.0;
    for (std::size_t i = 0; i < count; ++i) {
        buf[i] = static_cast<double>(samples[i]) * kInv;
    }
    if (sample_rate_hz != kRhythmSampleRate) {
        const std::size_t out_n = std::max<std::size_t>(
            1, static_cast<std::size_t>(std::lround(static_cast<double>(count) * kRhythmSampleRate / sample_rate_hz)));
        std::vector<double> resampled(out_n);
        const double step = static_cast<double>(count) / static_cast<double>(out_n);
        for (std::size_t i = 0; i < out_n; ++i) {
            const double pos = i * step;
            const std::size_t i0 = std::min(static_cast<std::size_t>(pos), count - 1);
            const std::size_t i1 = std::min(i0 + 1, count - 1);
            const double frac = pos - static_cast<double>(i0);
            resampled[i] = buf[i0] * (1.0 - frac) + buf[i1] * frac;
        }
        buf = std::move(resampled);
    }
    std::lock_guard<std::mutex> lk(mu_);
    push_48k_locked(buf.data(), buf.size(), now_s);
}

void RhythmAudioHub::feed_float(const float* samples,
                                std::size_t count,
                                int sample_rate_hz,
                                double now_s) {
    if (!consumer_enabled_.load(std::memory_order_acquire) || !samples || count == 0 || sample_rate_hz <= 0) {
        return;
    }
    std::vector<double> buf(count);
    for (std::size_t i = 0; i < count; ++i) buf[i] = static_cast<double>(samples[i]);
    if (sample_rate_hz != kRhythmSampleRate) {
        const std::size_t out_n = std::max<std::size_t>(
            1, static_cast<std::size_t>(std::lround(static_cast<double>(count) * kRhythmSampleRate / sample_rate_hz)));
        std::vector<double> resampled(out_n);
        const double step = static_cast<double>(count) / static_cast<double>(out_n);
        for (std::size_t i = 0; i < out_n; ++i) {
            const double pos = i * step;
            const std::size_t i0 = std::min(static_cast<std::size_t>(pos), count - 1);
            const std::size_t i1 = std::min(i0 + 1, count - 1);
            const double frac = pos - static_cast<double>(i0);
            resampled[i] = buf[i0] * (1.0 - frac) + buf[i1] * frac;
        }
        buf = std::move(resampled);
    }
    std::lock_guard<std::mutex> lk(mu_);
    push_48k_locked(buf.data(), buf.size(), now_s);
}

void RhythmAudioHub::push_48k_locked(const double* samples, std::size_t count, double now_s) {
    const bool had_gap = (last_feed_s_ > -1e17 && (now_s - last_feed_s_) > 0.25);
    last_feed_s_ = now_s;
    const double batch_dur_s = static_cast<double>(count) / static_cast<double>(kRhythmSampleRate);
    const double batch_start_s = now_s - batch_dur_s;
    const std::size_t prev_pending = pending_.size();
    pending_.insert(pending_.end(), samples, samples + count);

    std::size_t consumed = 0;
    bool mark_gap = had_gap;
    while (pending_.size() - consumed >= kRhythmHop) {
        RhythmAudioBlock blk;
        const double offset_s = (static_cast<double>(consumed) - static_cast<double>(prev_pending)) /
                                static_cast<double>(kRhythmSampleRate);
        blk.t_s = batch_start_s + offset_s;
        blk.position = total_samples_;
        blk.gap = mark_gap;
        mark_gap = false;
        std::copy_n(pending_.data() + consumed, kRhythmHop, blk.samples.data());
        ring_.push_back(std::move(blk));
        while (ring_.size() > kMaxRingBlocks) ring_.pop_front();
        total_samples_ += static_cast<std::int64_t>(kRhythmHop);
        consumed += kRhythmHop;
    }
    if (consumed > 0) {
        pending_.erase(pending_.begin(), pending_.begin() + static_cast<std::ptrdiff_t>(consumed));
    }
}

bool RhythmAudioHub::stream_active() const {
    std::lock_guard<std::mutex> lk(mu_);
    return stream_active_;
}

bool RhythmAudioHub::has_audible_recent_audio(double now_s, double window_s) const {
    std::lock_guard<std::mutex> lk(mu_);
    if (!stream_active_ || ring_.empty()) return false;
    const double since = now_s - std::max(0.5, window_s);
    std::size_t blocks = 0;
    double max_peak = 0.0;
    for (const auto& blk : ring_) {
        if (blk.t_s + static_cast<double>(kRhythmHop) / kRhythmSampleRate < since) continue;
        ++blocks;
        for (double v : blk.samples) {
            const double av = std::abs(v);
            if (av > max_peak) max_peak = av;
        }
    }
    const double dur_s = static_cast<double>(blocks * kRhythmHop) / static_cast<double>(kRhythmSampleRate);
    if (dur_s < kRhythmSilentCheckMinS) {
        // 刚启动不足 2 秒时若有信号直接放行，否则允许继续缓冲等待
        return max_peak >= kRhythmSilentPeak;
    }
    return max_peak >= kRhythmSilentPeak;
}

std::vector<RhythmAudioBlock> RhythmAudioHub::snapshot_since(double since_t_s) const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<RhythmAudioBlock> out;
    for (const auto& blk : ring_) {
        if (blk.t_s + static_cast<double>(kRhythmHop) / kRhythmSampleRate >= since_t_s) {
            out.push_back(blk);
        }
    }
    return out;
}

std::vector<RhythmAudioBlock> RhythmAudioHub::read_after(std::int64_t after_position) const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<RhythmAudioBlock> out;
    for (const auto& blk : ring_) {
        if (blk.position >= after_position) {
            out.push_back(blk);
        }
    }
    return out;
}

std::int64_t RhythmAudioHub::latest_position() const {
    std::lock_guard<std::mutex> lk(mu_);
    return total_samples_;
}

void RhythmAudioHub::reset_for_test() {
    std::lock_guard<std::mutex> lk(mu_);
    stream_active_ = false;
    last_feed_s_ = -1e18;
    total_samples_ = 0;
    pending_.clear();
    ring_.clear();
}

RhythmAudioHub& global_rhythm_audio_hub() noexcept {
    static RhythmAudioHub hub;
    return hub;
}

RhythmAudioScope::RhythmAudioScope(bool enable) : active_(enable) {
    if (active_) {
        global_rhythm_audio_hub().set_consumer_enabled(true);
    }
}

RhythmAudioScope::~RhythmAudioScope() {
    if (active_) {
        global_rhythm_audio_hub().set_consumer_enabled(false);
    }
}

}  // namespace petit
