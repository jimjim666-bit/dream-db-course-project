//===----------------------------------------------------------------------===//
//
//                         CMU-DB Project (15-445/645)
//                         ***DO NO SHARE PUBLICLY***
//
// Identification: src/include/storage/index/b_plus_tree.h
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

  /**
   * @brief Latch-coupled (crabbing) descent from the root to the leaf for `key`.
   *
   * On return `held` contains exactly the pages the caller still owns (pinned
   * and latched). For kSearch the returned leaf carries an R latch and every
   * ancestor was released as soon as the child R latch was acquired. For
   * kInsert/kDelete retained pages carry W latches; as soon as the current
   * child is "safe" for the operation all of its ancestors are released.
   *
   * The root page id is re-validated after latching the root so that a thread
   * which raced with a root split/collapse retries from the new root instead
   * of operating on a stale page.
   *
   * Returns nullptr if the tree is empty.
   */
  auto FindLeafPage(const KeyType &key, OpType op, Transaction *transaction, std::vector<Page *> &held) -> Page *;

  /** @brief Unlatch, unpin and clear every page in `held`. */
  void ReleaseHeld(Transaction *transaction, std::vector<Page *> &held, bool write);

  /** @brief Release every retained ancestor, keeping only `last` (the child). */
  void ReleaseAncestors(Page *last, Transaction *transaction, std::vector<Page *> &held, bool write);

  /** @brief Find a currently retained (latched+pinned) page by id, or nullptr. */
  auto FindHeldPage(const std::vector<Page *> &held, page_id_t page_id) -> Page *;

  /** @brief Split a full leaf; the new right sibling is W-latched and tracked in `held`. */
  void SplitLeaf(Page *leaf_page, Page *&new_page, KeyType &sep, std::vector<Page *> &held);

  /** @brief Split a full internal node; the new right sibling is tracked in `held`. */
  void SplitInternal(Page *internal_page, Page *&new_page, KeyType &sep, std::vector<Page *> &held);

  /** @brief Insert separator `key` and child `new_page` into `old_page`'s parent, splitting upwards. */
  void InsertIntoParent(Page *old_page, Page *new_page, const KeyType &key, std::vector<Page *> &held);

  /** @brief After a deletion, redistribute with a sibling or coalesce. */
  void CoalesceOrRedistribute(Page *node_page, std::vector<Page *> &held);

  /** @brief Merge two siblings under `parent_page`; handles latch/unpin/delete of the dropped page. */
  void Coalesce(Page *parent_page, Page *node_page, Page *sib_page, bool node_is_left,
                std::vector<Page *> &held);

  /** @brief Borrow one entry from a sibling and fix the parent separator. */
  void Redistribute(Page *parent_page, Page *node_page, Page *sib_page, int node_idx, int sib_idx,
                    std::vector<Page *> &held);

  /**
   * @brief Fetch a child whose parent pointer must be rewritten.
   * @return the page and whether this call acquired a fresh W latch. Pages
   *         already present in `held` are latched by the current thread and
   *         must not be re-latched/released here.
   */
  auto FetchChildForRewrite(page_id_t child_id, std::vector<Page *> &held, bool &latched) -> Page *;

  /** @brief Unlatch+unpin a page that is about to be deleted, remove it from `held`, then DeletePage. */
  void DropPage(Page *page, std::vector<Page *> &held);

  /**
   * @brief Persist root_page_id_ into the header page.
   *
   * Must be called while holding root_latch_, which serializes header page
   * updates across threads.
   */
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
  /** @brief Protects root_page_id_, the header record update, and root validation. */
  mutable std::mutex root_latch_;
  /** @brief Whether the header page already has a record for this index (protected by root_latch_). */
  bool header_record_exists_;
};

}  // namespace bustub
