#include "table/merger.h"

#include <cassert>

#include "db/internal_key.h"

namespace kestreldb {

namespace {

class MergingIterator : public Iterator {
 public:
  explicit MergingIterator(std::vector<std::unique_ptr<Iterator>> children)
      : children_(std::move(children)) {}

  bool Valid() const override { return current_ != nullptr; }

  void SeekToFirst() override {
    for (auto& c : children_) c->SeekToFirst();
    FindSmallest();
    direction_ = Direction::kForward;
  }

  void SeekToLast() override {
    for (auto& c : children_) c->SeekToLast();
    FindLargest();
    direction_ = Direction::kReverse;
  }

  void Seek(const Slice& target) override {
    for (auto& c : children_) c->Seek(target);
    FindSmallest();
    direction_ = Direction::kForward;
  }

  void Next() override {
    assert(Valid());
    if (direction_ != Direction::kForward) {
      Slice cur_key = key();
      for (auto& c : children_) {
        if (c.get() != current_) {
          c->Seek(cur_key);
          if (c->Valid() && InternalKeyComparator::Compare(cur_key, c->key()) == 0) {
            c->Next();
          }
        }
      }
      direction_ = Direction::kForward;
    }

    current_->Next();
    FindSmallest();
  }

  void Prev() override {
    assert(Valid());
    if (direction_ != Direction::kReverse) {
      Slice cur_key = key();
      for (auto& c : children_) {
        if (c.get() != current_) {
          c->Seek(cur_key);
          if (c->Valid()) {
            c->Prev();
          } else {
            c->SeekToLast();
          }
        }
      }
      direction_ = Direction::kReverse;
    }

    current_->Prev();
    FindLargest();
  }

  Slice key() const override {
    assert(Valid());
    return current_->key();
  }

  Slice value() const override {
    assert(Valid());
    return current_->value();
  }

  Status status() const override {
    for (const auto& c : children_) {
      Status s = c->status();
      if (!s.ok()) return s;
    }
    return Status::OK();
  }

 private:
  enum class Direction { kForward, kReverse };

  void FindSmallest() {
    Iterator* smallest = nullptr;
    for (auto& c : children_) {
      if (c->Valid()) {
        if (smallest == nullptr ||
            InternalKeyComparator::Compare(c->key(), smallest->key()) < 0) {
          smallest = c.get();
        }
      }
    }
    current_ = smallest;
  }

  void FindLargest() {
    Iterator* largest = nullptr;
    for (auto& c : children_) {
      if (c->Valid()) {
        if (largest == nullptr ||
            InternalKeyComparator::Compare(c->key(), largest->key()) > 0) {
          largest = c.get();
        }
      }
    }
    current_ = largest;
  }

  std::vector<std::unique_ptr<Iterator>> children_;
  Iterator* current_ = nullptr;
  Direction direction_ = Direction::kForward;
};

}  // namespace

std::unique_ptr<Iterator> NewMergingIterator(
    std::vector<std::unique_ptr<Iterator>> children) {
  if (children.size() == 1) {
    return std::move(children[0]);
  }
  return std::make_unique<MergingIterator>(std::move(children));
}

}  // namespace kestreldb
