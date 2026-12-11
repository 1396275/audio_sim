#pragma once

#include <juce_core/juce_core.h>
#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace AudioSim
{
struct CanFrame
{
    enum Flag : unsigned { extended = 1, fd = 2, brs = 4, remote = 8, error = 16, esi = 32 };
    int channel = 0;
    std::uint32_t id = 0;
    unsigned flags = 0;
    int length = 0, clockEpoch = 0;
    std::int64_t deviceUs = 0, receivedUs = 0, sequence = 0;
    bool clockAnchor = false;
    // dbcppp loads whole machine words when extracting a signal.
    std::array<std::uint8_t, 72> bytes {};
};

struct CanSignal
{
    juce::String key, message, name, unit;
    int channel = 0;
    std::uint32_t id = 0;
    bool extended = false;
};

struct CanValue
{
    CanSignal signal;
    double value = 0;
    std::int64_t deviceUs = 0, receivedUs = 0, sequence = 0;
    unsigned flags = 0;
    int clockEpoch = 0;
};

juce::String canIdText (std::uint32_t id, bool extended);
juce::String canFrameType (unsigned flags);
int canDlc (int length);

class CanDatabase
{
public:
    CanDatabase();
    ~CanDatabase();

    juce::Result load (const juce::File&, int channel);
    void clear();
    const std::vector<CanSignal>& signals() const;
    bool decode (const CanFrame&, std::vector<CanValue>& output) const;

private:
    struct Data;
    std::unique_ptr<Data> data;
};
}
