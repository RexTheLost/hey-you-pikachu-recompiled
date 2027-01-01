#include "vru_kws.h"
#include <iostream>
#include <vector>

// Construct a record to exercise framing independently of any game.
static std::vector<uint16_t> record(uint16_t frames, std::vector<uint16_t> phones) {
    std::vector<uint16_t> words{frames, uint16_t(phones.size())};
    words.insert(words.end(), phones.begin(), phones.end());
    uint16_t check = 0;
    for (auto w : words)
        check -= w;
    words.push_back(check);
    return words;
}
int main() {
    using vru_kws::us_phones;
    if (us_phones(record(6, {0x3fc, 0x24})) != "S IY1")
        return 1;
    if (us_phones(record(8, {0x3a5, 0x24, 0x03, 0x3c6})) != "P IY1 T")
        return 2;
    if (!us_phones(record(7, {0x3fc, 0x24})).empty())
        return 3;
    if (!us_phones(record(3, {0x8001})).empty())
        return 4;
    auto bad = record(6, {0x3fc, 0x24});
    bad.back()++;
    if (!us_phones(bad).empty())
        return 5;
    bad.pop_back();
    if (!us_phones(bad).empty() || !us_phones({}).empty())
        return 6;
    std::cout << "US record framing and phoneme checks passed\n";
}
