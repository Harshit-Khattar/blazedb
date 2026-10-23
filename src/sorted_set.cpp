#include "sorted_set.hpp"

#include <array>
#include <random>

namespace blazedb {

SortedSet::SortedSet() : head_(new Node{"", 0, std::vector<Level>(kMaxLevel)}) {}

SortedSet::~SortedSet() {
    clear();
    delete head_;
}

SortedSet::SortedSet(const SortedSet& other) : SortedSet() {
    for (const auto& [member, score] : other.scores_) {
        add(member, score);
    }
}

SortedSet& SortedSet::operator=(const SortedSet& other) {
    if (this != &other) {
        SortedSet copy(other);
        *this = std::move(copy);
    }
    return *this;
}

SortedSet::SortedSet(SortedSet&& other) noexcept
    : head_(std::exchange(other.head_, nullptr)), level_(other.level_), scores_(std::move(other.scores_)) {
    // The other object must stay valid (it is destroyed later): give it an empty list.
    other.head_ = new Node{"", 0, std::vector<Level>(kMaxLevel)};
    other.level_ = 1;
    other.scores_.clear();
}

SortedSet& SortedSet::operator=(SortedSet&& other) noexcept {
    if (this != &other) {
        std::swap(head_, other.head_);
        std::swap(level_, other.level_);
        std::swap(scores_, other.scores_);
    }
    return *this;
}

void SortedSet::clear() {
    if (head_ == nullptr) {
        return;
    }
    Node* node = head_->levels[0].next;
    while (node != nullptr) {
        Node* next = node->levels[0].next;
        delete node;
        node = next;
    }
    head_->levels.assign(kMaxLevel, Level{});
    level_ = 1;
    scores_.clear();
}

bool SortedSet::comes_before(const Node* node, double score, const std::string& member) {
    return node->score < score || (node->score == score && node->member < member);
}

int SortedSet::random_level() {
    // One generator for all sorted sets. A std::mt19937 is about 2.5 KB, and a member
    // would make every database value (a std::variant is as large as its largest type)
    // that large, also a short string.
    static std::mt19937 random{std::random_device{}()};
    // Each node is on level 1; with chance 1/4 also on level 2, 1/16 on level 3, ...
    std::uniform_real_distribution<double> chance(0.0, 1.0);
    int level = 1;
    while (level < kMaxLevel && chance(random) < kLevelUp) {
        ++level;
    }
    return level;
}

bool SortedSet::add(const std::string& member, double score) {
    auto existing = scores_.find(member);
    if (existing == scores_.end()) {
        scores_.emplace(member, score);
        insert_node(member, score);
        return true;
    }
    if (existing->second != score) {
        // A new score means a new position: take the node out and put it in again.
        erase_node(member, existing->second);
        existing->second = score;
        insert_node(member, score);
    }
    return false;
}

bool SortedSet::remove(const std::string& member) {
    auto existing = scores_.find(member);
    if (existing == scores_.end()) {
        return false;
    }
    erase_node(member, existing->second);
    scores_.erase(existing);
    return true;
}

std::optional<double> SortedSet::score(const std::string& member) const {
    auto existing = scores_.find(member);
    if (existing == scores_.end()) {
        return std::nullopt;
    }
    return existing->second;
}

void SortedSet::insert_node(const std::string& member, double score) {
    // For each level: the last node before the new one, and its position.
    std::array<Node*, kMaxLevel> previous{};
    std::array<std::size_t, kMaxLevel> previous_rank{};

    Node* node = head_;
    for (int i = level_ - 1; i >= 0; --i) {
        previous_rank[i] = i == level_ - 1 ? 0 : previous_rank[i + 1];
        while (node->levels[i].next != nullptr && comes_before(node->levels[i].next, score, member)) {
            previous_rank[i] += node->levels[i].span;
            node = node->levels[i].next;
        }
        previous[i] = node;
    }

    int level = random_level();
    if (level > level_) {
        for (int i = level_; i < level; ++i) {
            previous_rank[i] = 0;
            previous[i] = head_;
            head_->levels[i].span = scores_.size() - 1;  // The size before this member.
        }
        level_ = level;
    }

    Node* inserted = new Node{member, score, std::vector<Level>(level)};
    for (int i = 0; i < level; ++i) {
        inserted->levels[i].next = previous[i]->levels[i].next;
        previous[i]->levels[i].next = inserted;
        // The old link is split in two: up to the new node, and from it onward.
        inserted->levels[i].span = previous[i]->levels[i].span - (previous_rank[0] - previous_rank[i]);
        previous[i]->levels[i].span = (previous_rank[0] - previous_rank[i]) + 1;
    }
    // The higher links jump over one more member now.
    for (int i = level; i < level_; ++i) {
        previous[i]->levels[i].span++;
    }
}

void SortedSet::erase_node(const std::string& member, double score) {
    std::array<Node*, kMaxLevel> previous{};
    Node* node = head_;
    for (int i = level_ - 1; i >= 0; --i) {
        while (node->levels[i].next != nullptr && comes_before(node->levels[i].next, score, member)) {
            node = node->levels[i].next;
        }
        previous[i] = node;
    }

    Node* target = node->levels[0].next;  // It exists: the hash map said so.
    for (int i = 0; i < level_; ++i) {
        if (previous[i]->levels[i].next == target) {
            previous[i]->levels[i].span += target->levels[i].span - 1;
            previous[i]->levels[i].next = target->levels[i].next;
        } else {
            previous[i]->levels[i].span--;
        }
    }
    while (level_ > 1 && head_->levels[level_ - 1].next == nullptr) {
        --level_;
    }
    delete target;
}

std::optional<std::size_t> SortedSet::rank(const std::string& member) const {
    std::optional<double> member_score = score(member);
    if (!member_score) {
        return std::nullopt;
    }
    std::size_t rank = 0;
    const Node* node = head_;
    for (int i = level_ - 1; i >= 0; --i) {
        while (node->levels[i].next != nullptr &&
               (comes_before(node->levels[i].next, *member_score, member) ||
                node->levels[i].next->member == member)) {
            rank += node->levels[i].span;
            node = node->levels[i].next;
        }
        if (node != head_ && node->member == member) {
            return rank - 1;  // Spans count 1-based positions.
        }
    }
    return std::nullopt;
}

const SortedSet::Node* SortedSet::node_at(std::size_t rank) const {
    std::size_t traversed = 0;
    const Node* node = head_;
    for (int i = level_ - 1; i >= 0; --i) {
        while (node->levels[i].next != nullptr && traversed + node->levels[i].span <= rank) {
            traversed += node->levels[i].span;
            node = node->levels[i].next;
        }
        if (traversed == rank) {
            return node;
        }
    }
    return nullptr;
}

std::vector<SortedSet::Entry> SortedSet::range_by_rank(std::size_t first, std::size_t last) const {
    std::vector<Entry> entries;
    entries.reserve(last - first + 1);
    // Jump to the first position in O(log n), then walk forward on the bottom level.
    const Node* node = node_at(first + 1);
    for (std::size_t i = first; i <= last && node != nullptr; ++i) {
        entries.emplace_back(node->member, node->score);
        node = node->levels[0].next;
    }
    return entries;
}

std::vector<SortedSet::Entry> SortedSet::range_by_score(double min, double max) const {
    const Node* node = head_;
    for (int i = level_ - 1; i >= 0; --i) {
        while (node->levels[i].next != nullptr && node->levels[i].next->score < min) {
            node = node->levels[i].next;
        }
    }
    std::vector<Entry> entries;
    for (node = node->levels[0].next; node != nullptr && node->score < max; node = node->levels[0].next) {
        entries.emplace_back(node->member, node->score);
    }
    return entries;
}

}  // namespace blazedb
