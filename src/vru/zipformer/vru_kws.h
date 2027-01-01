#pragma once
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace vru_kws {
std::string us_phones(std::span<const uint16_t> record);
struct Entry {
    std::string name;              // Optional label for additional pronunciations.
    std::vector<uint16_t> pattern; // Optional complete US record, including header and checksum
};
struct Match {
    int index = -1;
    float coverage = 0;
    std::string name;
};
class Recognizer {
  public:
    explicit Recognizer(const std::filesystem::path &data);
    ~Recognizer();
    // One call per utterance. Samples are 16 kHz mono, in [-1, 1].
    Match recognize(std::span<const float> samples, std::span<const Entry> entries) const;
    std::string keywords(std::span<const Entry> entries) const;

  private:
    enum class Pass { Normal, Pitch, Filtered, Adaptive };
    std::string build_keywords(std::span<const Entry> entries, Pass pass) const;
    struct Impl;
    std::unique_ptr<Impl> impl;
};
} // namespace vru_kws
