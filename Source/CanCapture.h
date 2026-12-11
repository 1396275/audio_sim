#pragma once

#include <juce_core/juce_core.h>
#include <memory>
#include <vector>

namespace AudioSim
{
class CanCapture
{
public:
    CanCapture();
    ~CanCapture();

    juce::Result start (const juce::File& sdk, const juce::var& configuration);
    bool poll (std::vector<juce::var>& messages);
    void requestStop();
    void close();

private:
    struct Process;
    std::unique_ptr<Process> process;
};
}
