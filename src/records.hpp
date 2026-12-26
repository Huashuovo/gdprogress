#pragma once
#include <algorithm>
#include <map>
#include <utility>
#include <vector>

namespace progress {
enum class Mode { unknown, classic, platformer };
// GD uses one timed ID space (daily, weekly, event). Keep the full ID:
// a level may be featured more than once. -1 denotes the gauntlet copy.
using Key = std::pair<int, int>;
struct Best {
    int id;
    Mode mode;
    int normal;
    int practice;
    int variant = 0;
    int attempts = -1, practiceAttempts = -1;
    int coinCount = -1, coins = 0, pendingCoins = 0;
    int bestMs = -1, points = -1;
    int playSeconds = -1, first = 0, last = 0, completions = -1;
    // Snapshot counters, not session totals. -1 when only the completion flag exists.
    int levelVersion = -1, levelStars = -1, orbCompletion = -1;
    int jumps = -1, clicks = -1, clicksTime = -1, clicksPoints = -1;
    Key key() const { return {id, variant}; }
    bool operator==(Best const&) const = default;
};

inline int earliest(int a, int b) {
    return a > 0 && b > 0 ? std::min(a, b) : std::max(a, b);
}

inline int minCoinCount(int mask) {
    if (mask & 4) return 3;
    if (mask & 2) return 2;
    if (mask & 1) return 1;
    return 0;
}

// Game-thread only. Keep newer snapshots dirty when an older HTTP ACK arrives.
class Records {
    std::map<Key, Best> known, dirty;
    Key recent{};
public:
    size_t size() const { return known.size(); }
    bool pending() const { return !dirty.empty(); }
    void requeue() { dirty = known; }

    int bestNormal(int id) const {
        int best = -1;
        for (auto it = known.lower_bound({id, -1}); it != known.end() && it->first.first == id; ++it) {
            best = std::max(best, it->second.normal);
        }
        return best;
    }

    int bestNormalVariant(int id, int variant) const {
        auto it = known.find({id, variant});
        return it == known.end() ? -1 : it->second.normal;
    }

    bool enrichStars(int id, int stars) {
        if (stars < 0) return false;
        bool found = false;
        for (auto it = known.lower_bound({id, -1}); it != known.end() && it->first.first == id; ++it) {
            found = true;
            if (it->second.levelStars < 0) {
                it->second.levelStars = stars;
                dirty[it->first] = it->second;
            }
        }
        return found;
    }

    void add(Best row, bool live = false) {
        if (row.id <= 0 || row.normal < 0 || row.normal > 100 ||
            row.practice < -1 || row.practice > 100 || row.variant < -1 || row.variant > 300000) return;
        row.coins &= 7;
        row.pendingCoins = (row.pendingCoins & 7) & ~row.coins;
        if (row.mode != Mode::unknown) {
            row.coinCount = std::max(row.coinCount, minCoinCount(row.coins | row.pendingCoins));
        }
        auto key = row.key();
        if (auto it = known.find(key); it != known.end()) {
            auto const& prev = it->second;
            if (row.mode == Mode::unknown) {
                int incNormal = row.normal;
                int incStars = row.levelStars;
                int incCoins = row.coins;
                row = prev;
                if (prev.mode == Mode::platformer) {
                    if (incNormal == 100) row.normal = 100;
                } else {
                    row.normal = std::max(prev.normal, incNormal);
                }
                if (row.levelStars < 0 && incStars >= 0) row.levelStars = incStars;
                row.coins |= incCoins;
                row.pendingCoins &= ~row.coins;
                if (row.mode != Mode::unknown) {
                    row.coinCount = std::max(row.coinCount, minCoinCount(row.coins | row.pendingCoins));
                }
            } else {
                if (prev.mode != Mode::unknown && prev.mode != row.mode) return;
                if (row.mode == Mode::platformer) {
                    row.normal = (row.normal == 100 || prev.normal == 100) ? 100 : 0;
                } else {
                    row.normal = std::max(row.normal, prev.normal);
                }
                row.practice = std::max(row.practice, prev.practice);
                row.attempts = std::max(row.attempts, prev.attempts);
                row.practiceAttempts = std::max(row.practiceAttempts, prev.practiceAttempts);
                row.playSeconds = std::max(row.playSeconds, prev.playSeconds);
                row.completions = std::max(row.completions, prev.completions);
                row.first = earliest(row.first, prev.first);
                row.last = std::max(row.last, prev.last);
                row.bestMs = earliest(row.bestMs, prev.bestMs);
                row.points = std::max(row.points, prev.points);
                if (row.levelStars < 0 && prev.levelStars >= 0) row.levelStars = prev.levelStars;
                row.coins |= prev.coins;
                row.pendingCoins = (row.pendingCoins | prev.pendingCoins) & ~row.coins;
                row.coinCount = std::max({row.coinCount, prev.coinCount, minCoinCount(row.coins | row.pendingCoins)});
            }
            if (prev == row) return;
        }
        known[key] = dirty[key] = row;
        if (live) recent = key;
    }

    static constexpr size_t limit = 128;
    bool pendingAfter(std::vector<Best> const& rows) const {
        return dirty.size() > rows.size();
    }

    std::vector<Best> batch(size_t maxCount = limit) const {
        size_t cap = std::clamp<size_t>(maxCount, 1, limit);
        std::vector<Best> result;
        result.reserve(std::min(cap, dirty.size()));
        if (auto it = dirty.find(recent); it != dirty.end()) result.push_back(it->second);
        auto appendBucket = [&](auto pred) {
            for (auto it = dirty.rbegin(); it != dirty.rend() && result.size() < cap; ++it) {
                if (it->first == recent) continue;
                if (pred(it->second)) result.push_back(it->second);
            }
        };
        // Upload newest completed Demons first, then other completions, then partial runs.
        appendBucket([](Best const& r) { return r.normal == 100 && r.levelStars == 10; });
        appendBucket([](Best const& r) { return r.normal == 100 && r.levelStars != 10; });
        appendBucket([](Best const& r) { return r.normal < 100; });
        return result;
    }

    void drop(Key const& key) {
        dirty.erase(key);
    }

    void ack(std::vector<Best> const& rows) {
        for (auto const& row : rows) {
            auto it = dirty.find(row.key());
            if (it != dirty.end() && it->second == row) dirty.erase(it);
        }
    }
};
}
