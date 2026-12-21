#include "petit/rhythm_audio.hpp"
#include "rhythm_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <numeric>

namespace petit {

namespace {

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
        const double ang = (inverse ? 2.0 : -2.0) * rhythm_detail::kPi / static_cast<double>(len);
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

} // namespace

namespace rhythm_detail {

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

std::vector<double> normalize_unit_zero_mean(std::vector<double> v, std::size_t max_len) {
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

} // namespace rhythm_detail

using rhythm_detail::irfft_vec;
using rhythm_detail::kPi;
using rhythm_detail::rfft_vec;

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

    constexpr std::size_t kGrid = 1u << 15;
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
    const double cutoff = kRatio;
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

} // namespace petit
