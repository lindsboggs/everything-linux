// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <iterator>
#include <memory>
#include <vector>

// Immutable snapshots share leaves. A live batch copies only touched leaves.
template <class T> class IndexPages {
    static constexpr size_t Page = 512;
    std::vector<std::shared_ptr<std::vector<T>>> pages_;
    size_t size_ = 0;

  public:
    IndexPages() = default;
    explicit IndexPages(std::vector<T> data) {
        for (size_t i = 0; i < data.size(); i += Page)
            pages_.push_back(std::make_shared<std::vector<T>>(
                data.begin() + i, data.begin() + std::min(data.size(), i + Page)));
        size_ = data.size();
    }
    size_t size() const { return size_; }
    size_t capacity() const { return pages_.size() * Page; }
    bool empty() const { return !size_; }
    const T &operator[](size_t row) const { return (*pages_[row / Page])[row % Page]; }
    T &edit(size_t row) {
        auto &page = pages_[row / Page];
        if (!page.unique())
            page = std::make_shared<std::vector<T>>(*page);
        return (*page)[row % Page];
    }
    void push_back(T value) {
        if (size_ % Page == 0) {
            auto p = std::make_shared<std::vector<T>>();
            p->reserve(Page);
            pages_.push_back(p);
        }
        auto &p = pages_.back();
        if (!p.unique())
            p = std::make_shared<std::vector<T>>(*p);
        p->push_back(value);
        ++size_;
    }
    const auto &pages() const { return pages_; }
};

// A sorted sequence with rank access for the UI and leaf iteration for searches.
// Inserts/deletes move entries within a leaf, not across an entire drive order.
template <class T> class IndexSequence {
    static constexpr size_t Leaf = 4096;
    std::vector<std::shared_ptr<std::vector<T>>> leaves_;
    std::vector<size_t> ends_;
    size_t size_ = 0;
    void recount() {
        size_ = 0;
        ends_.clear();
        ends_.reserve(leaves_.size());
        for (auto &leaf : leaves_) {
            size_ += leaf->size();
            ends_.push_back(size_);
        }
    }
    size_t leafAt(size_t row) const {
        return std::upper_bound(ends_.begin(), ends_.end(), row) - ends_.begin();
    }
    auto &editLeaf(size_t n) {
        auto &p = leaves_[n];
        if (!p.unique())
            p = std::make_shared<std::vector<T>>(*p);
        return *p;
    }

  public:
    IndexSequence() = default;
    explicit IndexSequence(std::vector<T> data) {
        for (size_t i = 0; i < data.size(); i += Leaf)
            leaves_.push_back(std::make_shared<std::vector<T>>(
                data.begin() + i, data.begin() + std::min(data.size(), i + Leaf)));
        recount();
    }
    size_t size() const { return size_; }
    size_t capacity() const { return size_; }
    bool empty() const { return !size_; }
    const T &operator[](size_t row) const {
        auto leaf = leafAt(row);
        return (*leaves_[leaf])[row - (leaf ? ends_[leaf - 1] : 0)];
    }
    void reserve(size_t n) {
        leaves_.reserve((n + Leaf - 1) / Leaf);
        ends_.reserve((n + Leaf - 1) / Leaf);
    }
    void push_back(T value) {
        if (leaves_.empty() || leaves_.back()->size() >= Leaf) {
            auto p = std::make_shared<std::vector<T>>();
            p->reserve(Leaf);
            leaves_.push_back(p);
            ends_.push_back(size_);
        }
        editLeaf(leaves_.size() - 1).push_back(value);
        ++size_;
        ends_.back() = size_;
    }
    template <class Less> void eraseSorted(const std::vector<T> &keys, Less less) {
        for (auto key : keys) {
            auto it = std::lower_bound(leaves_.begin(), leaves_.end(), key,
                                       [&](auto &leaf, T key) { return less(leaf->back(), key); });
            if (it == leaves_.end())
                continue;
            auto n = size_t(it - leaves_.begin());
            auto &leaf = editLeaf(n);
            auto pos = std::lower_bound(leaf.begin(), leaf.end(), key, less);
            if (pos != leaf.end() && *pos == key)
                leaf.erase(pos);
            if (leaf.empty())
                leaves_.erase(leaves_.begin() + n);
        }
        recount();
    }
    template <class Less> void insertSorted(const std::vector<T> &keys, Less less) {
        for (auto key : keys) {
            if (leaves_.empty()) {
                leaves_.push_back(std::make_shared<std::vector<T>>(1, key));
                continue;
            }
            auto it = std::lower_bound(leaves_.begin(), leaves_.end(), key,
                                       [&](auto &leaf, T key) { return less(leaf->back(), key); });
            auto n = it == leaves_.end() ? leaves_.size() - 1 : size_t(it - leaves_.begin());
            auto &leaf = editLeaf(n);
            leaf.insert(std::lower_bound(leaf.begin(), leaf.end(), key, less), key);
            if (leaf.size() > Leaf * 2) {
                auto half = leaf.begin() + leaf.size() / 2;
                auto right = std::make_shared<std::vector<T>>(half, leaf.end());
                leaf.erase(half, leaf.end());
                leaves_.insert(leaves_.begin() + n + 1, right);
            }
        }
        recount();
    }
    const auto &leaves() const { return leaves_; }
    class Iterator {
        const IndexSequence *owner_ = nullptr;
        size_t row_ = 0, leaf_ = 0, offset_ = 0;
        void locate() {
            if (row_ >= owner_->size_) {
                leaf_ = owner_->leaves_.size();
                offset_ = 0;
                return;
            }
            leaf_ = owner_->leafAt(row_);
            offset_ = row_ - (leaf_ ? owner_->ends_[leaf_ - 1] : 0);
        }

      public:
        using iterator_category = std::random_access_iterator_tag;
        using value_type = T;
        using difference_type = std::ptrdiff_t;
        using pointer = const T *;
        using reference = const T &;
        Iterator() = default;
        Iterator(const IndexSequence *owner, size_t row) : owner_(owner), row_(row) { locate(); }
        reference operator*() const { return (*owner_->leaves_[leaf_])[offset_]; }
        Iterator &operator++() {
            ++row_;
            if (++offset_ == owner_->leaves_[leaf_]->size()) {
                ++leaf_;
                offset_ = 0;
            }
            return *this;
        }
        Iterator operator++(int) {
            auto old = *this;
            ++*this;
            return old;
        }
        Iterator &operator--() {
            --row_;
            locate();
            return *this;
        }
        Iterator &operator+=(difference_type n) {
            row_ += n;
            locate();
            return *this;
        }
        Iterator &operator-=(difference_type n) { return *this += -n; }
        Iterator operator+(difference_type n) const {
            auto i = *this;
            return i += n;
        }
        Iterator operator-(difference_type n) const {
            auto i = *this;
            return i -= n;
        }
        difference_type operator-(const Iterator &other) const {
            return difference_type(row_) - difference_type(other.row_);
        }
        reference operator[](difference_type n) const { return *(*this + n); }
        bool operator==(const Iterator &other) const { return row_ == other.row_ && owner_ == other.owner_; }
        auto operator<=>(const Iterator &other) const { return row_ <=> other.row_; }
    };
    Iterator begin() const { return {this, 0}; }
    Iterator end() const { return {this, size_}; }
};

template <class T, template <class> class Container> class IndexSharedArray {
  public:
    std::shared_ptr<Container<T>> values = std::make_shared<Container<T>>();
    size_t size() const { return values->size(); }
    size_t capacity() const { return values->capacity(); }
    bool empty() const { return values->empty(); }
    const T &operator[](size_t row) const { return (*values)[row]; }
    auto begin() const { return values->begin(); }
    auto end() const { return values->end(); }
    IndexSharedArray &operator=(std::vector<T> &&data) {
        values = std::make_shared<Container<T>>(std::move(data));
        return *this;
    }
};
