#pragma once

#include <complex>
#include <cstddef>
#include <deque>
#include <string>
#include <string_view>
#include <vector>

#include "petit/common/math/angle.hpp"

namespace petit::rhythm_detail {

using common::kPi;

inline constexpr double kExtraScore = 0.50;
inline constexpr double kConfidentScore = 0.55;
inline constexpr double kConfidentMargin = 0.15;
inline constexpr double kKeyWindowSlots = 0.5;
inline constexpr double kMissPenalty = 2.0;
inline constexpr double kExtraPenalty = 2.0;
inline constexpr double kPatternWeight = 1.0;
inline constexpr double kSongStartPrior = 3.0;
inline constexpr double kTempoMismatchPrior = -4.0;
inline constexpr double kCountdownTempoTol = 0.03;
inline constexpr double kLibraryTempoTol = 0.025;
inline constexpr double kPruneMargin = 8.0;
inline constexpr double kDecideLead = 2.0;
inline constexpr double kLockLead = 6.0;
inline constexpr int kLockMinRounds = 2;
inline constexpr int kMaxMisses = 1;
inline constexpr int kMaxExtras = 1;
inline constexpr std::size_t kFitMinPoints = 4;
inline constexpr double kFitOutlierS = 0.025;
inline constexpr double kFitPriorWeight = 400.0;
inline constexpr double kWhooshFitTolS = 0.06;
inline constexpr double kTempoGroupTol = 0.001;
inline constexpr int kPhaseFitMinNotes = 6;
inline constexpr double kPhaseFitMinR = 0.75;
inline constexpr int kKnownMisfitRounds = 3;

std::vector<std::complex<double>> rfft_vec(const double* x, std::size_t len, std::size_t nfft);
std::vector<double> irfft_vec(const std::vector<std::complex<double>>& spec, std::size_t nfft);
std::vector<double> normalize_unit_zero_mean(std::vector<double> v, std::size_t max_len = 0);
std::vector<double> newest_root_energy(const std::deque<double>& sig_hist,
                                       std::size_t win_len,
                                       std::size_t length);

std::string level_cn(std::string_view level);
double median_vec(std::vector<double> v);

} // namespace petit::rhythm_detail
