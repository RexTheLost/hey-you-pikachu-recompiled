#pragma once
#include <cstddef>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace vru_kws::detail {
using Pronunciation = std::pair<std::string, std::size_t>;

// Create alternatives for the current ordered dictionary only.
std::vector<Pronunciation> sound_variants(std::span<const Pronunciation> originals);

// Shorten a buffered 16 kHz utterance without scaling its fundamental frequency.
std::vector<float> compress_speech(std::span<const float> input);
} // namespace vru_kws::detail
