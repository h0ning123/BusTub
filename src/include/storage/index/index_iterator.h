//===----------------------------------------------------------------------===//
//
//                         CMU-DB Project (15-445/645)
//                         ***DO NO SHARE PUBLICLY***
//
// Identification: src/include/index/index_iterator.h
//
// Copyright (c) 2018, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//
/**
 * index_iterator.h
 * For range scan of b+ tree
 */
#pragma once
#include <iterator>
#include <memory>

#include "storage/page/b_plus_tree_leaf_page.h"

namespace bustub {

#define INDEXITERATOR_TYPE IndexIterator<KeyType, ValueType, KeyComparator>

INDEX_TEMPLATE_ARGUMENTS
class IndexIterator {
 public:
  using iterator_category = std::forward_iterator_tag;
  using value_type = MappingType;
  using difference_type = std::ptrdiff_t;
  using pointer = const value_type *;
  using reference = const value_type &;

  IndexIterator() = default;
  auto IsEnd() const -> bool { return page_ == nullptr; }
  auto operator*() const -> reference;
  auto operator->() const -> pointer { return &**this; }
  auto operator++(int) -> IndexIterator {
    auto previous = *this;
    ++(*this);
    return previous;
  }
  auto operator++() -> IndexIterator &;
  auto operator==(const IndexIterator &other) const -> bool { return page_ == other.page_ && slot_ == other.slot_; }
  auto operator!=(const IndexIterator &other) const -> bool { return !(*this == other); }

 private:
  template <typename K, typename V, typename C>
  friend class BPlusTree;
  using LeafPage = BPlusTreeLeafPage<KeyType, ValueType, KeyComparator>;
  // Copies share one read latch and pin, but advance their positions independently.
  using ReadPage = std::shared_ptr<Page>;
  static auto Read(BufferPoolManager *bpm, page_id_t id) -> ReadPage;
  IndexIterator(BufferPoolManager *bpm, ReadPage page, int slot);
  void AdvanceToNextLeaf();

  BufferPoolManager *bpm_{nullptr};
  ReadPage page_;
  int slot_{0};
};

}  // namespace bustub
