#pragma once

#include <juce_core/juce_core.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>

namespace AudioSim
{
// The CAN worker writes these histories. Audio readers take a single try-lock
// per block and keep their own cursor, so fan-out has no effect on acquisition.
class CanSignalFeed
{
public:
    static constexpr size_t capacity = 8192;
    struct Point { std::int64_t timeUs = 0; double value = 0; };
    struct Cursor { std::uint64_t generation = 0, next = 0; };
    struct Read { size_t count = 0; bool reset = false; };

    void publish (Point point)
    {
        const juce::SpinLock::ScopedLockType guard (lock);
        if (next > 0)
        {
            const auto previous = points[(next - 1) % capacity].timeUs;
            point.timeUs = std::max (previous, point.timeUs);
        }
        points[next++ % capacity] = point;
    }

    Read readAfter (Cursor& cursor, std::span<Point> output) const
    {
        const juce::SpinLock::ScopedTryLockType guard (lock);
        if (!guard.isLocked()) return {};
        const auto oldest = next - std::min<std::uint64_t> (next, capacity);
        const bool reset = cursor.generation != generation || cursor.next < oldest || cursor.next > next;
        auto first = reset ? oldest : cursor.next;
        first = std::max (first, next - std::min<std::uint64_t> (next, output.size()));
        for (auto i = first; i < next; ++i) output[(size_t) (i - first)] = points[i % capacity];
        cursor = { generation, next };
        return { (size_t) (next - first), reset };
    }

    void reset()
    {
        const juce::SpinLock::ScopedLockType guard (lock);
        ++generation;
        next = 0;
    }

private:
    mutable juce::SpinLock lock;
    std::array<Point, capacity> points {};
    std::uint64_t generation = 1, next = 0;
};

class CanSignalHub
{
public:
    std::shared_ptr<CanSignalFeed> subscribe (const juce::String& key)
    {
        std::lock_guard guard (mutex);
        std::erase_if (feeds, [] (const auto& item) { return item.second.expired(); });
        auto& slot = feeds[key];
        if (auto existing = slot.lock()) return existing;
        auto feed = std::make_shared<CanSignalFeed>();
        slot = feed;
        return feed;
    }

    void publish (const juce::String& key, CanSignalFeed::Point point)
    {
        std::lock_guard guard (mutex);
        if (auto item = feeds.find (key); item != feeds.end())
            if (auto feed = item->second.lock()) feed->publish (point);
    }

    void reset (int channel = -1)
    {
        std::lock_guard guard (mutex);
        const auto prefix = juce::String (channel) + "/";
        for (const auto& [key, weak] : feeds)
            if (channel < 0 || key.startsWith (prefix))
                if (auto feed = weak.lock()) feed->reset();
    }

private:
    std::mutex mutex;
    std::unordered_map<juce::String, std::weak_ptr<CanSignalFeed>> feeds;
};
}
