/**
 * index_iterator.cpp
 */
#include <cassert>

#include "common/exception.h"
#include "storage/index/index_iterator.h"

namespace bustub {

INDEX_TEMPLATE_ARGUMENTS
auto INDEXITERATOR_TYPE::Read(BufferPoolManager *bpm, page_id_t id) -> ReadPage {
  auto *page = bpm->FetchPage(id);
  if (page == nullptr) {
    throw Exception(ExceptionType::OUT_OF_MEMORY, "No frame available for a B+ tree read");
  }
  page->RLatch();
  return ReadPage(page, [bpm, id](Page *p) {
    p->RUnlatch();
    bpm->UnpinPage(id, false);
  });
}

INDEX_TEMPLATE_ARGUMENTS
INDEXITERATOR_TYPE::IndexIterator(BufferPoolManager *bpm, ReadPage page, int slot)
    : bpm_(bpm), page_(std::move(page)), slot_(slot) {
  if (page_ != nullptr && slot_ == reinterpret_cast<LeafPage *>(page_->GetData())->GetSize()) {
    AdvanceToNextLeaf();
  }
}

INDEX_TEMPLATE_ARGUMENTS
void INDEXITERATOR_TYPE::AdvanceToNextLeaf() {
  auto *leaf = reinterpret_cast<const LeafPage *>(page_->GetData());
  auto next = leaf->GetNextPageId();
  // Writers acquire neighboring leaf latches in this same left-to-right order.
  page_ = next == INVALID_PAGE_ID ? nullptr : Read(bpm_, next);
  slot_ = 0;
}

INDEX_TEMPLATE_ARGUMENTS
auto INDEXITERATOR_TYPE::operator*() const -> reference {
  assert(!IsEnd());
  return reinterpret_cast<const LeafPage *>(page_->GetData())->EntryAt(slot_);
}

INDEX_TEMPLATE_ARGUMENTS
auto INDEXITERATOR_TYPE::operator++() -> INDEXITERATOR_TYPE & {
  assert(!IsEnd());
  if (slot_ + 1 == reinterpret_cast<const LeafPage *>(page_->GetData())->GetSize()) {
    AdvanceToNextLeaf();
  } else {
    ++slot_;
  }
  return *this;
}

template class IndexIterator<GenericKey<4>, RID, GenericComparator<4>>;

template class IndexIterator<GenericKey<8>, RID, GenericComparator<8>>;

template class IndexIterator<GenericKey<16>, RID, GenericComparator<16>>;

template class IndexIterator<GenericKey<32>, RID, GenericComparator<32>>;

template class IndexIterator<GenericKey<64>, RID, GenericComparator<64>>;

}  // namespace bustub
