/**
 * index_iterator.cpp
 */
#include <cassert>

#include "storage/index/index_iterator.h"

namespace bustub {

INDEX_TEMPLATE_ARGUMENTS
INDEXITERATOR_TYPE::IndexIterator() : leaf_page_(nullptr), index_(0), bpm_(nullptr) {}

/*
 * The caller transfers ownership of one R latch + one pin on `leaf_page`.
 * The latch/pin are released when the iterator advances past the page or is
 * destroyed.
 */
INDEX_TEMPLATE_ARGUMENTS
INDEXITERATOR_TYPE::IndexIterator(Page *leaf_page, int index, BufferPoolManager *bpm)
    : leaf_page_(leaf_page), index_(index), bpm_(bpm) {}

INDEX_TEMPLATE_ARGUMENTS
INDEXITERATOR_TYPE::~IndexIterator() {
  if (leaf_page_ != nullptr && bpm_ != nullptr) {
    leaf_page_->RUnlatch();
    bpm_->UnpinPage(leaf_page_->GetPageId(), false);
    leaf_page_ = nullptr;
  }
}

INDEX_TEMPLATE_ARGUMENTS
auto INDEXITERATOR_TYPE::IsEnd() -> bool { return leaf_page_ == nullptr; }

INDEX_TEMPLATE_ARGUMENTS
auto INDEXITERATOR_TYPE::operator*() -> const MappingType & {
  auto *leaf = reinterpret_cast<B_PLUS_TREE_LEAF_PAGE_TYPE *>(leaf_page_->GetData());
  return leaf->PairAt(index_);
}

INDEX_TEMPLATE_ARGUMENTS
auto INDEXITERATOR_TYPE::operator++() -> INDEXITERATOR_TYPE & {
  auto *leaf = reinterpret_cast<B_PLUS_TREE_LEAF_PAGE_TYPE *>(leaf_page_->GetData());
  ++index_;
  if (index_ >= leaf->GetSize()) {
    page_id_t next_page_id = leaf->GetNextPageId();
    Page *old_page = leaf_page_;
    if (next_page_id == INVALID_PAGE_ID) {
      old_page->RUnlatch();
      bpm_->UnpinPage(old_page->GetPageId(), false);
      leaf_page_ = nullptr;
      index_ = 0;
    } else {
      Page *next_page = bpm_->FetchPage(next_page_id);
      // Acquire the next leaf R latch before releasing the current one
      // (left-to-right coupling along the leaf chain).
      next_page->RLatch();
      old_page->RUnlatch();
      bpm_->UnpinPage(old_page->GetPageId(), false);
      leaf_page_ = next_page;
      index_ = 0;
    }
  }
  return *this;
}

INDEX_TEMPLATE_ARGUMENTS
auto INDEXITERATOR_TYPE::operator==(const IndexIterator &itr) const -> bool {
  if (leaf_page_ == nullptr || itr.leaf_page_ == nullptr) {
    return leaf_page_ == itr.leaf_page_;
  }
  return leaf_page_->GetPageId() == itr.leaf_page_->GetPageId() && index_ == itr.index_;
}

INDEX_TEMPLATE_ARGUMENTS
auto INDEXITERATOR_TYPE::operator!=(const IndexIterator &itr) const -> bool { return !(*this == itr); }

template class IndexIterator<GenericKey<4>, RID, GenericComparator<4>>;
template class IndexIterator<GenericKey<8>, RID, GenericComparator<8>>;
template class IndexIterator<GenericKey<16>, RID, GenericComparator<16>>;
template class IndexIterator<GenericKey<32>, RID, GenericComparator<32>>;
template class IndexIterator<GenericKey<64>, RID, GenericComparator<64>>;

}  // namespace bustub
