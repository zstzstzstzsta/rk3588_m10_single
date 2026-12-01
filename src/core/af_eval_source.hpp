#pragma once

#include <string>

namespace rkdv {
namespace af {

enum class AfEvalSource {
    CPU_TENENGRAD = 0,
    CPU_COC_BOX7 = 1,
    ISP_HARDWARE = 2
};

inline bool parseAfEvalSource(const std::string &s, AfEvalSource &out) {
    if (s == "cpu" || s == "CPU" || s == "0" || s == "CPU_TENENGRAD" || s == "CPU_TEN") {
        out = AfEvalSource::CPU_TENENGRAD;
        return true;
    }
    if (s == "cpu_coc" || s == "CPU_COC" || s == "1" || s == "CPU_COC_BOX7") {
        out = AfEvalSource::CPU_COC_BOX7;
        return true;
    }
    if (s == "isp" || s == "ISP" || s == "2" || s == "ISP_HARDWARE") {
        out = AfEvalSource::ISP_HARDWARE;
        return true;
    }
    return false;
}

inline const char *afEvalSourceToString(AfEvalSource s) {
    switch (s) {
        case AfEvalSource::CPU_COC_BOX7: return "cpu_coc";
        case AfEvalSource::ISP_HARDWARE: return "isp";
        case AfEvalSource::CPU_TENENGRAD:
        default: return "cpu";
    }
}

inline const char *afEvalSourceToName(AfEvalSource s) {
    switch (s) {
        case AfEvalSource::CPU_COC_BOX7: return "CPU_COC";
        case AfEvalSource::ISP_HARDWARE: return "ISP";
        case AfEvalSource::CPU_TENENGRAD:
        default: return "CPU_TEN";
    }
}

} // namespace af
} // namespace rkdv
