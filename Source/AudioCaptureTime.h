#pragma once

#include <cstdint>

namespace AudioSim
{
struct AudioCaptureTime
{
    std::uint64_t stream = 0;
    std::int64_t deviceFrame = -1;
    std::int64_t qpcUs = -1;
    bool gap = false;

    bool valid() const { return stream != 0 && deviceFrame >= 0 && qpcUs >= 0; }
};

// Process-wide monotonic time. Windows uses the same QPC clock as WASAPI
// capture positions and the 32-bit ZLG receive process.
std::int64_t captureClockUs();
}
