//===----------------------------------------------------------------------===//
//
//                         CMU-DB Project (15-445/645)
//                         ***DO NO SHARE PUBLICLY***
//
// Identification: src/include/index/b_plus_tree.h
//
// Copyright (c) 2018, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//
#pragma once

#include <mutex>
#include <queue>
#include <string>
#include <vector>

#include "concurrency/transaction.h"
#include "storage/index/index_iterator.h"
#include "storage/page/b_plus_tree_internal_page.h"
#include "storage/page/b_plus_tree_leaf_page.h"

namespace bustub {

#define BPLUSTREE_TYPE BPlusTree<KeyType, ValueType, KeyComparator>

/**
 * Main class providing the API for the Interactive B+ Tree.
 *
 * Implementation of simple b+ tree data structure where internal pages direct
 * the search and leaf pages contain actual data.
 * (1) We only support unique key
 * (2) support insert & remove
 * (3) The structure should shrink and grow dynamically
 * (4) Implement index iterator for range scan
 */
INDEX_TEMPLATE_ARGUMENTS
class BPlusTree {
  using InternalPage = BPlusTreeInternalPage<KeyType, page_id_t, KeyComparator>;
  using LeafPage = BPlusTreeLeafPage<KeyType, ValueType, KeyComparator>;

 public:
  explicit BPlusTree(std::string name, BufferPoolManager *buffer_pool_manager, const KeyComparator &comparator,
                     int leaf_max_size = LEAF_PAGE_SIZE, int internal_max_size = INTERNAL_PAGE_SIZE);

  // Returns true if this B+ tree has no keys and values.
  auto IsEmpty() const -> bool;

  // Insert a key-value pair into this B+ tree.
  auto Insert(const KeyType &key, const ValueType &value, Transaction *transaction = nullptr) -> bool;

  // Remove a key and its value from this B+ tree.
  void Remove(const KeyType &key, Transaction *transaction = nullptr);

  // return the value associated with a given key
  auto GetValue(const KeyType &key, std::vector<ValueType> *result, Transaction *transaction = nullptr) -> bool;

  // return the page id of the root node
  auto GetRootPageId() -> page_id_t;

  // index iterator
  auto Begin() -> INDEXITERATOR_TYPE;
  auto Begin(const KeyType &key) -> INDEXITERATOR_TYPE;
  auto End() -> INDEXITERATOR_TYPE;

  // print the B+ tree
  void Print(BufferPoolManager *bpm);

  // draw the B+ tree
  void Draw(BufferPoolManager *bpm, const std::string &outf);

  // read data from file and insert one by one
  void InsertFromFile(const std::string &file_name, Transaction *transaction = nullptr);

  // read data from file and remove one by one
  void RemoveFromFile(const std::string &file_name, Transaction *transaction = nullptr);

 private:
  enum class OpType { kSearch, kInsert, kDelete };

  /** @brief Traverse from the root to the leaf that should hold `key`, latching along the way. */
  auto FindLeafPage(const KeyType &key, OpType op, Transaction *transaction, std::vector<Page *> &held) -> Page *;

  /** @brief Create the very first leaf page and make it the root. */
  void StartNewTree(const KeyType &key, const ValueType &value, Transaction *transaction);

  /** @brief Insert the separator key and the newly split child into the parent, splitting upwards if needed. */
  void InsertIntoParent(Page *old_page, Page *new_page, const KeyType &key, Transaction *transaction);

  /** @brief Split a leaf page; returns the new right-hand page and the separator key. */
  void SplitLeaf(Page *leaf_page, Page *&new_page, KeyType &sep);

  /** @brief Split an internal page; returns the new right-hand page and the separator key. */
  void SplitInternal(Page *internal_page, Page *&new_page, KeyType &sep);

  /** @brief After a deletion, redistribute with a sibling or coalesce two siblings together. */
  void CoalesceOrRedistribute(Page *node_page, Transaction *transaction);

  /** @brief Merge `node_page` and `sib_page` under `parent_page`, then fix the parent recursively. */
  void Coalesce(Page *parent_page, Page *node_page, Page *sib_page, bool node_is_left, Transaction *transaction);

  /** @brief Borrow one entry from `sib_page` into `node_page` and fix the parent separator. */
  void Redistribute(Page *parent_page, Page *node_page, Page *sib_page, int node_idx, int sib_idx);

  /** @brief Release every latch recorded in `held` and unpin those pages; also clear the txn page set. */
  void ReleaseAllLocks(Transaction *transaction, std::vector<Page *> &held, bool write);

  void UpdateRootPageId(int insert_record = 0);

  /* Debug Routines for FREE!! */
  void ToGraph(BPlusTreePage *page, BufferPoolManager *bpm, std::ofstream &out) const;

  void ToString(BPlusTreePage *page, BufferPoolManager *bpm) const;

  // member variable
  std::string index_name_;
  page_id_t root_page_id_;
  BufferPoolManager *buffer_pool_manager_;
  KeyComparator comparator_;
  int leaf_max_size_;
  int internal_max_size_;
  /** @brief Protects reads/writes of `root_page_id_` across threads. */
  std::mutex root_latch_;
  /** @brief Coarse guard serializing write operations while the per-page crabbing settles. */
  std::mutex op_latch_;
};

}  // namespace bustub
