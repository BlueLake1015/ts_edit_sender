// Checks a transport stream against the rules of H.222.0 / ISO/IEC 13818-1, without using the code
// that is being tested.
#pragma once

#include "TestStream.h"

#include <string>
#include <vector>

namespace test {

struct Rules
{
    int videoBuffer = 0;        // bytes in the receiver for coded pictures (cpb_size, vbv_buffer_size); 0: not checked
    bool buffers = true;        // transport and main buffers of the receiver model (2.4.2)
    bool intervals = true;      // PCR every 100 ms, PTS every 700 ms
};

struct Verdict
{
    std::vector<std::string> violations; // each kind once, with the first place and how often
    double tableBuffer = 0;     // highest filling of the 512 bytes for the tables of a program
    double tableStore = 0;      // and of the 1536 bytes behind it
    int clockJumps = 0;         // that the stream announces
    int countdowns = 0;         // splice_countdown values that were right
    std::vector<int> pmtVersions;
    bool has(const std::string &text) const;
    std::string text() const;
};

Verdict checkStandard(const Bytes &stream, const Rules &rules = {});

} // namespace test
