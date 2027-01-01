#include "vru_kws.h"
#include <string_view>

namespace vru_kws {
using namespace std;

// Inferred US sound families. The VRU has several context-dependent versions
// of each sound. English stress and rhotic vowels are approximations here.
// References: https://pastebin.com/ajLzRLze and https://pastebin.com/JWwSVUS7
namespace {
struct Family {
    uint16_t first, last;
    string_view phones;
};
constexpr Family families[] = {{3, 6, ""},           {9, 0x27, "IY"},        {0x3c, 0x48, "IH"},
                               {0x5d, 0x69, "EH"},   {0x7e, 0x8a, "AE"},     {0x99, 0xab, "AH0"},
                               {0xba, 0xcc, "AH"},   {0xcf, 0xed, "UW"},     {0xf9, 0xf9, "Y"},
                               {0x102, 0x10b, "UH"}, {0x123, 0x12f, "AO"},   {0x144, 0x150, "AA"},
                               {0x165, 0x192, "EY"}, {0x195, 0x1b3, "AY"},   {0x1ce, 0x1d4, "OY"},
                               {0x1dd, 0x1f5, "AW"}, {0x1f8, 0x216, "OW"},   {0x219, 0x21f, "AO R"},
                               {0x225, 0x237, "ER"}, {0x23a, 0x23a, "AO R"}, {0x240, 0x258, "AA R"},
                               {0x273, 0x273, "ER"}, {0x276, 0x276, "UH R"}, {0x288, 0x288, "IH R"},
                               {0x297, 0x29d, "ER"}, {0x2a3, 0x2b8, "EH R"}, {0x2be, 0x2dc, "AO R"},
                               {0x2df, 0x2ee, "L"},  {0x2f1, 0x300, "R"},    {0x303, 0x30f, "Y"},
                               {0x315, 0x321, "W"},  {0x327, 0x336, "M"},    {0x339, 0x348, "N"},
                               {0x34b, 0x35a, "NG"}, {0x35d, 0x360, "CH"},   {0x363, 0x366, "JH"},
                               {0x369, 0x36c, "DH"}, {0x36f, 0x37e, "B"},    {0x381, 0x390, "D"},
                               {0x393, 0x3a2, "G"},  {0x3a5, 0x3b4, "P"},    {0x3b7, 0x3c6, "T"},
                               {0x3c9, 0x3d8, "K"},  {0x3db, 0x3de, "Z"},    {0x3e4, 0x3e4, "ZH"},
                               {0x3e7, 0x3ea, "V"},  {0x3ed, 0x3f0, "F"},    {0x3f3, 0x3f6, "TH"},
                               {0x3f9, 0x3fc, "S"},  {0x3ff, 0x402, "SH"},   {0x405, 0x411, "HH"},
                               {0x426, 0x43b, ""}};
} // namespace

// Accept a complete osVoiceSetWord record without the trailing zero word.
string us_phones(span<const uint16_t> record) {
    if (record.size() < 4 || record.size() != size_t(record[1]) + 3)
        return {};
    unsigned sum = 0, frames = 0;
    for (auto x : record)
        sum += x;
    if (sum % 65536)
        return {};
    bool stressed = false;
    string result;
    for (auto code : record.subspan(2, record[1])) {
        if (!code || code % 3)
            return {};
        frames += code <= 6 || code >= 0x426 ? 1 : (code >= 0x369 && code <= 0x3d8 ? 2 : 3);
        const Family *match = nullptr;
        for (auto &f : families)
            if (code >= f.first && code <= f.last) {
                match = &f;
                break;
            }
        if (!match)
            return {};
        string p(match->phones);
        if (p.empty())
            continue;
        if (p.size() >= 2 && string_view("AEIOU").find(p.front()) != string_view::npos && p != "AH0") {
            char stress = !stressed ? '1' : (p == "ER" || p == "IH" || p == "AH" ? '0' : '2');
            p.insert(2, 1, stress);
            stressed = true;
        }
        if (!result.empty())
            result += ' ';
        result += p;
    }
    return frames == record[0] ? result : string{};
}
} // namespace vru_kws
