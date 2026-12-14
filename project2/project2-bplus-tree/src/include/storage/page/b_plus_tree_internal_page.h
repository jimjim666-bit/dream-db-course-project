//===----------------------------------------------------------------------===//
//
//                         CMU-DB Project (15-445/645)
//                         ***DO NO SHARE PUBLICLY***
//
// Identification: src/include/page/b_plus_tree_internal_page.h
//
// Copyright (c) 2018, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//
#pragma once

#include <queue>

#include "storage/page/b_plus_tree_page.h"

namespace bustub {

#define B_PLUS_TREE_INTERNAL_PAGE_TYPE BPlusTreeInternalPage<KeyType, ValueType, KeyComparator>
#define INTERNAL_PAGE_HEADER_SIZE 24
#define INTERNAL_PAGE_SIZE ((BUSTUB_PAGE_SIZE - INTERNAL_PAGE_HEADER_SIZE) / (sizeof(MappingType)))
/**
 * Store n indexed keys and n+1 child pointers (page_id) within internal page.
 * Pointer PAGE_ID(i) points to a subtree in which all keys K satisfy:
 * K(i) <= K < K(i+1).
 * NOTE: since the number of keys does not equal to number of child pointers,
 * the first key always remains invalid. That is to say, any search/lookup
 * should ignore the first key.
 *
 * Internal page format (keys are stored in increasing order):
 *  --------------------------------------------------------------------------
 * | HEADER | KEY(1)+PAGE_ID(1) | KEY(2)+PAGE_ID(2) | ... | KEY(n)+PAGE_ID(n) |
 *  --------------------------------------------------------------------------
 */
INDEX_TEMPLATE_ARGUMENTS
class BPlusTreeInternalPage : public BPlusTreePage {
 public:
  // must call initialize method after "create" a new node
  void Init(page_id_t page_id, page_id_t parent_id = INVALID_PAGE_ID, int max_size = INTERNAL_PAGE_SIZE);

  auto KeyAt(int index) const -> KeyType;
  void SetKeyAt(int index, const KeyType &key);
  auto ValueAt(int index) const -> ValueType;
  void SetValueAt(int index, const ValueType &value);

  /**
   * @brief Return the child slot index that should contain `key`.
   *
   * Slot 0's key is invalid; keys at slot i (i >= 1) separate child i-1 and
   * child i. We scan from the largest slot downwards: the first slot whose key
   * is <= key wins, otherwise we fall back to slot 0.
   */
  auto Lookup(const KeyType &key, const KeyComparator &comparator) const -> int;

  /** @brief Insert a (key, value) pair at `index`, shifting later entries right. */
  void InsertAt(int index, const KeyType &key, const ValueType &value);

  /** @brief Remove the entry at `index`, shifting later entries left. */
  void RemoveAt(int index);

  /** @brief Move the right half of this node into `new_node` and fix child parent pointers. */
  void MoveHalfTo(B_PLUS_TREE_INTERNAL_PAGE_TYPE *new_node, BufferPoolManager *bpm);

  /** @brief Read/write the raw mapping at `index` (used by the tree split/merge routines). */
  auto PairAt(int index) -> MappingType & { return array_[index]; }

 private:
  // Flexible array member for page data.
  MappingType array_[1];
};
}  // namespace bustub
