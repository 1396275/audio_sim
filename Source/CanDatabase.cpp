#include "CanDatabase.h"
#include <dbcppp/Network.h>
#include <algorithm>
#include <cmath>
#include <sstream>
#include <unordered_map>

#if JUCE_WINDOWS
 #include <windows.h>
#endif

namespace AudioSim
{
juce::String canIdText (std::uint32_t id, bool extended)
{
    return "0x" + juce::String::toHexString ((int) id).toUpperCase().paddedLeft ('0', extended ? 8 : 3);
}

juce::String canFrameType (unsigned flags)
{
    if (flags & CanFrame::error) return "Error";
    if (flags & CanFrame::remote) return "RTR";
    if (!(flags & CanFrame::fd)) return "CAN";
    return (flags & CanFrame::brs) ? "CAN FD + BRS" : "CAN FD";
}

int canDlc (int length)
{
    constexpr std::array fdLengths { 0, 1, 2, 3, 4, 5, 6, 7, 8, 12, 16, 20, 24, 32, 48, 64 };
    return (int) std::distance (fdLengths.begin(), std::lower_bound (fdLengths.begin(), fdLengths.end(), length));
}

namespace
{
constexpr std::uint32_t extendedId = 0x80000000u;
using Signal = dbcppp::ISignal;

juce::String dbcText (const std::string& text)
{
    if (juce::CharPointer_UTF8::isValidString (text.c_str(), (int) text.size() + 1))
        return juce::String::fromUTF8 (text.data(), (int) text.size());
#if JUCE_WINDOWS
    const auto length = MultiByteToWideChar (CP_ACP, 0, text.data(), (int) text.size(), nullptr, 0);
    if (length > 0)
    {
        std::wstring wide ((size_t) length, L'\0');
        MultiByteToWideChar (CP_ACP, 0, text.data(), (int) text.size(), wide.data(), length);
        return juce::String (wide.c_str(), (size_t) length);
    }
#endif
    return juce::String::createStringFromData (text.data(), (int) text.size());
}

struct MuxCondition
{
    const Signal* selector = nullptr;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
};

struct DecodedSignal
{
    const Signal* signal = nullptr;
    size_t index = 0;
    std::vector<MuxCondition> mux;
};

struct DecodedMessage
{
    int length = 0;
    std::vector<DecodedSignal> signals;
};

bool validSignal (const Signal& signal)
{
    return signal.BitSize() > 0 && signal.BitSize() <= 64
        && !signal.Error (Signal::EErrorCode::SignalExceedsMessageSize)
        && !signal.Error (Signal::EErrorCode::WrongBitSizeForExtendedDataType);
}

// Compile multiplexor ranges once, including multiplexed multiplexors. Reject
// missing selectors and cycles instead of emitting an inactive branch.
bool compileMux (const Signal& signal, const dbcppp::IMessage& message,
                 std::vector<MuxCondition>& output, std::vector<const Signal*>& stack)
{
    if (std::find (stack.begin(), stack.end(), &signal) != stack.end()) return false;
    stack.push_back (&signal);
    for (const auto& mux : signal.SignalMultiplexerValues())
    {
        const Signal* selector = nullptr;
        for (const auto& item : message.Signals())
            if (item.Name() == mux.SwitchName()) { selector = &item; break; }
        if (selector == nullptr || !validSignal (*selector) || mux.ValueRanges_Size() == 0
            || !compileMux (*selector, message, output, stack))
            return false;
        MuxCondition condition { selector, {} };
        for (const auto& range : mux.ValueRanges())
            condition.ranges.emplace_back (range.from, range.to);
        output.push_back (std::move (condition));
    }
    if (signal.SignalMultiplexerValues_Size() == 0 && signal.MultiplexerIndicator() == Signal::EMultiplexer::MuxValue)
    {
        const auto* selector = message.MuxSignal();
        if (selector == nullptr || !validSignal (*selector)) return false;
        const auto value = signal.MultiplexerSwitchValue();
        output.push_back ({ selector, { { value, value } } });
    }
    stack.pop_back();
    return true;
}
}

struct CanDatabase::Data
{
    std::unique_ptr<dbcppp::INetwork> network;
    std::unordered_map<std::uint32_t, DecodedMessage> byId;
    std::vector<CanSignal> signals;
};

CanDatabase::CanDatabase() : data (std::make_unique<Data>()) {}
CanDatabase::~CanDatabase() = default;

juce::Result CanDatabase::load (const juce::File& path, int channel)
{
    if (!path.existsAsFile()) return juce::Result::fail ("DBC file is unavailable.");
    if (path.getSize() > 32 * 1024 * 1024)
        return juce::Result::fail ("DBC file exceeds 32 MiB.");
    juce::MemoryBlock bytes;
    if (!path.loadFileAsData (bytes) || bytes.getSize() == 0)
        return juce::Result::fail ("Cannot read the DBC file.");
    auto text = std::string (static_cast<const char*> (bytes.getData()), bytes.getSize());
    if (text.compare (0, 3, "\xef\xbb\xbf") == 0) text.erase (0, 3);
    std::istringstream input (std::move (text));
    auto next = std::make_unique<Data>();
    try
    {
        next->network = dbcppp::INetwork::LoadDBCFromIs (input);
        if (!next->network) return juce::Result::fail ("Invalid DBC syntax.");
        for (const auto& message : next->network->Messages())
        {
            const auto identifier = message.Id();
            const bool extended = (identifier & extendedId) != 0;
            const auto id = (std::uint32_t) (identifier & ~std::uint64_t (extendedId));
            if (identifier > UINT32_MAX || id > (extended ? 0x1fffffffu : 0x7ffu) || message.MessageSize() > 64)
                continue;
            auto [position, inserted] = next->byId.emplace ((std::uint32_t) identifier, DecodedMessage {});
            if (!inserted)
                return juce::Result::fail ("Duplicate DBC message ID " + canIdText (id, extended) + ".");
            auto& parsed = position->second;
            parsed.length = (int) message.MessageSize();
            const auto name = dbcText (message.Name());
            for (const auto& signal : message.Signals())
            {
                if (!validSignal (signal)) continue;
                DecodedSignal item;
                item.signal = &signal;
                std::vector<const Signal*> stack;
                if (!compileMux (signal, message, item.mux, stack)) continue;
                item.index = next->signals.size();
                const auto signalName = dbcText (signal.Name());
                const auto key = juce::String (channel) + "/" + canIdText (id, extended) + "/" + signalName;
                next->signals.push_back ({ key, name, signalName, dbcText (signal.Unit()), channel, id, extended });
                parsed.signals.push_back (std::move (item));
            }
        }
    }
    catch (const std::exception& error)
    {
        return juce::Result::fail ("DBC could not be loaded: " + juce::String (error.what()));
    }
    if (next->signals.empty()) return juce::Result::fail ("The DBC contains no decodable CAN signals.");
    data = std::move (next);
    return juce::Result::ok();
}

void CanDatabase::clear() { data = std::make_unique<Data>(); }
const std::vector<CanSignal>& CanDatabase::signals() const { return data->signals; }

bool CanDatabase::decode (const CanFrame& frame, std::vector<CanValue>& output) const
{
    if (frame.flags & (CanFrame::remote | CanFrame::error)) return false;
    const auto key = frame.id | ((frame.flags & CanFrame::extended) ? extendedId : 0u);
    const auto found = data->byId.find (key);
    if (found == data->byId.end() || frame.length < found->second.length) return false;
    for (const auto& item : found->second.signals)
    {
        const bool active = std::all_of (item.mux.begin(), item.mux.end(), [&](const MuxCondition& condition)
        {
            const auto value = condition.selector->Decode (frame.bytes.data());
            return std::any_of (condition.ranges.begin(), condition.ranges.end(), [&](const auto& range)
            {
                return value >= range.first && value <= range.second;
            });
        });
        if (!active) continue;
        const auto value = item.signal->RawToPhys (item.signal->Decode (frame.bytes.data()));
        if (std::isfinite (value))
            output.push_back ({ data->signals[item.index], value, frame.deviceUs, frame.receivedUs,
                                frame.sequence, frame.flags, frame.clockEpoch });
    }
    return true;
}
}
