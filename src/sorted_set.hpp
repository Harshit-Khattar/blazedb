#pragma once

#include <cstddef>
#include <optional>
#include <random>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace blazedb {

// A Redis sorted set: unique members, each with a score, kept in order of
// (score, member). Members with the same score are in byte order of their names.
//
// Like Redis, it uses two structures together:
//   - a hash map, member -> score, so that ZSCORE and "does it exist?" are O(1);
//   - a skip list, sorted by (score, member). Each link also stores its "span": how
//     many members it jumps over. Adding the spans on the way to a member gives its
//     position, so ZRANK and ZRANGE by position are O(log n), not O(n).
class SortedSet {
public:
    using Entry = std::pair<std::string, double>;  // member, score

    SortedSet();
    ~SortedSet();
    SortedSet(const SortedSet& other);
    SortedSet& operator=(const SortedSet& other);
    SortedSet(SortedSet&& other) noexcept;
    SortedSet& operator=(SortedSet&& other) noexcept;

    // Adds `member`, or changes its score. Returns true if the member is new.
    bool add(const std::string& member, double score);

    // Removes `member`. Returns false if it was not in the set.
    bool remove(const std::string& member);

    std::optional<double> score(const std::string& member) const;

    // The 0-based position of `member` in the order, or nullopt if it is not in the set.
    std::optional<std::size_t> rank(const std::string& member) const;

    std::size_t size() const { return scores_.size(); }
    bool empty() const { return scores_.empty(); }

    // The members at positions `first` to `last` (both included, 0-based, last < size()).
    std::vector<Entry> range_by_rank(std::size_t first, std::size_t last) const;

    // The members with a score from `min` (included) to `max` (not included), in order.
    // O(log n) to find the start, then one step for each member.
    std::vector<Entry> range_by_score(double min, double max) const;

private:
    static constexpr int kMaxLevel = 32;     // Enough for 4^32 members.
    static constexpr double kLevelUp = 0.25;  // The chance that a node has one more level.

    struct Node;
    struct Level {
        Node* next = nullptr;
        std::size_t span = 0;  // How many positions this link moves forward.
    };
    struct Node {
        std::string member;
        double score = 0;
        std::vector<Level> levels;
    };

    // True if (score, member) comes before the node in the order.
    static bool comes_before(const Node* node, double score, const std::string& member);

    int random_level();
    void insert_node(const std::string& member, double score);
    void erase_node(const std::string& member, double score);
    const Node* node_at(std::size_t rank) const;  // 1-based rank
    void clear();

    Node* head_;  // A sentinel node with kMaxLevel levels. It holds no member.
    int level_ = 1;
    std::unordered_map<std::string, double> scores_;
    std::mt19937 random_{std::random_device{}()};
};

}  // namespace blazedb
