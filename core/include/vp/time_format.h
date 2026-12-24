#pragma once
#include <string>

namespace vp {
// "0:07", "24:10", "1:03:42". Negative or non-finite input gives "0:00".
std::string format_time(double seconds);
// Text of the offer shown when a file with a remembered position opens: "Resume from 24:10".
std::string resume_label(double seconds);
}
