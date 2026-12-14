#include <algorithm>
#include <cassert>
#include <string>

#include "common/exception.h"
#include "common/logger.h"
#include "common/rid.h"
#include "storage/index/b_plus_tree.h"
#include "storage/page/header_page.h"

namespace bustub {
INDEX_TEMPLATE_ARGUMENTS
BPLUSTREE_TYPE::BPlusTree(std::string name, BufferPoolManager *buffer_pool_manager, const KeyComparator &comparator,
                          int leaf_max_size, int internal_max_size)
    : index_name_(std::move(name)),
      root_page_id_(INVALID_PAGE_ID),
      buffer_pool_manager_(buffer_pool_manager),
      comparator_(comparator),
      leaf_max_size_(leaf_max_size),
      internal_max_size_(internal_max_size),
      header_record_exists_(false) {}

/*
 * Helper function to decide whether current b+tree is empty
 */
INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::IsEmpty() const -> bool {
  std::lock_guard<std::mutex> guard(root_latch_);
  return root_page_id_ == INVALID_PAGE_ID;
}

namespace {
/*
 * A node is safe for insertion if one more entry fits without reaching the
 * split threshold (size + 1 < max_size).
 */
template <class NodeType>
auto InsertSafe(NodeType *node) -> bool {
  return node->GetSize() + 1 < node->GetMaxSize();
}
}  // namespace

/*****************************************************************************
 * SEARCH
 *****************************************************************************/
INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::GetValue(const KeyType &key, std::vector<ValueType> *result, Transaction *transaction) -> bool {
  std::vector<Page *> held;
  Page *leaf_page = FindLeafPage(key, OpType::kSearch, transaction, held);
  if (leaf_page == nullptr) {
    return false;
  }
  auto *leaf = reinterpret_cast<LeafPage *>(leaf_page->GetData());
  int idx = leaf->Lookup(key, comparator_);
  bool found = false;
  if (idx != -1) {
    result->push_back(leaf->ValueAt(idx));
    found = true;
  }
  ReleaseHeld(transaction, held, false);
  return found;
}

/*****************************************************************************
 * INSERTION
 *****************************************************************************/
INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::Insert(const KeyType &key, const ValueType &value, Transaction *transaction) -> bool {
  for (;;) {
    // Empty-tree insertion is serialized on root_latch_ and double-checked so
    // two threads can never create two competing roots.
    {
      std::lock_guard<std::mutex> guard(root_latch_);
      if (root_page_id_ == INVALID_PAGE_ID) {
        page_id_t root_id;
        Page *root_page = buffer_pool_manager_->NewPage(&root_id);
        if (root_page == nullptr) {
          return false;
        }
        auto *leaf = reinterpret_cast<LeafPage *>(root_page->GetData());
        leaf->Init(root_id, INVALID_PAGE_ID, leaf_max_size_);
        leaf->Insert(key, value, comparator_);
        root_page_id_ = root_id;
        // The very first root inserts a header record; a re-created root after
        // the tree was emptied must update the existing record instead.
        UpdateRootPageId(header_record_exists_ ? 0 : 1);
        header_record_exists_ = true;
        buffer_pool_manager_->UnpinPage(root_id, true);
        return true;
      }
    }

    std::vector<Page *> held;
    Page *leaf_page = FindLeafPage(key, OpType::kInsert, transaction, held);
    if (leaf_page == nullptr) {
      // Another thread emptied the tree between the check above and the
      // descent; retry from scratch.
      continue;
    }
    auto *leaf = reinterpret_cast<LeafPage *>(leaf_page->GetData());

    if (!leaf->Insert(key, value, comparator_)) {
      ReleaseHeld(transaction, held, true);
      return false;  // duplicate key
    }

    if (leaf->GetSize() >= leaf->GetMaxSize()) {
      Page *new_page = nullptr;
      KeyType sep{};
      SplitLeaf(leaf_page, new_page, sep, held);
      InsertIntoParent(leaf_page, new_page, sep, held);
    }

    ReleaseHeld(transaction, held, true);
    return true;
  }
}

/*****************************************************************************
 * REMOVE
 *****************************************************************************/
INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::Remove(const KeyType &key, Transaction *transaction) {
  std::vector<Page *> held;
  Page *leaf_page = FindLeafPage(key, OpType::kDelete, transaction, held);
  if (leaf_page == nullptr) {
    return;
  }
  auto *leaf = reinterpret_cast<LeafPage *>(leaf_page->GetData());
  int idx = leaf->Lookup(key, comparator_);
  if (idx == -1) {
    ReleaseHeld(transaction, held, true);
    return;
  }
  leaf->RemoveAt(idx);

  if (leaf->IsRootPage()) {
    if (leaf->GetSize() == 0) {
      // The last entry of a root leaf was removed: reset the root before
      // dropping the page, while still holding its W latch.
      {
        std::lock_guard<std::mutex> guard(root_latch_);
        root_page_id_ = INVALID_PAGE_ID;
        UpdateRootPageId(0);
      }
      DropPage(leaf_page, held);  // W-unlatch, unpin, DeletePage, remove from held
    }
  } else if (leaf->GetSize() < leaf->GetMinSize()) {
    CoalesceOrRedistribute(leaf_page, held);
  }

  ReleaseHeld(transaction, held, true);
}

/*****************************************************************************
 * INDEX ITERATOR
 *****************************************************************************/
INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::Begin() -> INDEXITERATOR_TYPE {
  for (;;) {
    root_latch_.lock();
    page_id_t root_id = root_page_id_;
    if (root_id == INVALID_PAGE_ID) {
      root_latch_.unlock();
      return INDEXITERATOR_TYPE();
    }
    Page *page = buffer_pool_manager_->FetchPage(root_id);
    root_latch_.unlock();
    if (page == nullptr) {
      continue;
    }

    page->RLatch();
    root_latch_.lock();
    bool still_root = (root_page_id_ == root_id);
    root_latch_.unlock();
    if (!still_root) {
      page->RUnlatch();
      buffer_pool_manager_->UnpinPage(root_id, false);
      continue;
    }

    auto *node = reinterpret_cast<BPlusTreePage *>(page->GetData());
    while (!node->IsLeafPage()) {
      auto *internal = reinterpret_cast<InternalPage *>(page->GetData());
      page_id_t child_id = internal->ValueAt(0);
      Page *child = buffer_pool_manager_->FetchPage(child_id);
      child->RLatch();
      page->RUnlatch();
      buffer_pool_manager_->UnpinPage(page->GetPageId(), false);
      page = child;
      node = reinterpret_cast<BPlusTreePage *>(page->GetData());
    }
    // Latch + pin ownership is transferred to the iterator.
    return INDEXITERATOR_TYPE(page, 0, buffer_pool_manager_);
  }
}

INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::Begin(const KeyType &key) -> INDEXITERATOR_TYPE {
  std::vector<Page *> held;
  Page *leaf_page = FindLeafPage(key, OpType::kSearch, nullptr, held);
  if (leaf_page == nullptr) {
    return INDEXITERATOR_TYPE();
  }

  for (;;) {
    auto *leaf = reinterpret_cast<LeafPage *>(leaf_page->GetData());
    int idx = 0;
    while (idx < leaf->GetSize() && comparator_(leaf->KeyAt(idx), key) < 0) {
      ++idx;
    }
    if (idx < leaf->GetSize()) {
      // Latch + pin ownership of the single retained leaf transfers to iterator.
      held.clear();
      return INDEXITERATOR_TYPE(leaf_page, idx, buffer_pool_manager_);
    }
    // Every key in this leaf is smaller than `key`: advance to the next leaf.
    page_id_t next_id = leaf->GetNextPageId();
    if (next_id == INVALID_PAGE_ID) {
      ReleaseHeld(nullptr, held, false);
      return INDEXITERATOR_TYPE();
    }
    Page *next_page = buffer_pool_manager_->FetchPage(next_id);
    if (next_page == nullptr) {
      ReleaseHeld(nullptr, held, false);
      return INDEXITERATOR_TYPE();
    }
    // Latch the successor before releasing the current leaf (left-to-right
    // coupling keeps the chain stable while the current R latch is held).
    next_page->RLatch();
    leaf_page->RUnlatch();
    buffer_pool_manager_->UnpinPage(leaf_page->GetPageId(), false);
    held.clear();
    leaf_page = next_page;
    held.push_back(leaf_page);
  }
}

INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::End() -> INDEXITERATOR_TYPE { return INDEXITERATOR_TYPE(); }

INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::GetRootPageId() -> page_id_t {
  std::lock_guard<std::mutex> guard(root_latch_);
  return root_page_id_;
}

/*****************************************************************************
 * ROOT PAGE PERSISTENCE
 *****************************************************************************/
INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::UpdateRootPageId(int insert_record) {
  // Callers must hold root_latch_.
  auto *header_page = static_cast<HeaderPage *>(buffer_pool_manager_->FetchPage(HEADER_PAGE_ID));
  if (insert_record != 0) {
    header_page->InsertRecord(index_name_, root_page_id_);
  } else {
    header_page->UpdateRecord(index_name_, root_page_id_);
  }
  buffer_pool_manager_->UnpinPage(HEADER_PAGE_ID, true);
}

/*****************************************************************************
 * LATCH CRABBING
 *****************************************************************************/
INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::FindLeafPage(const KeyType &key, OpType op, Transaction *transaction,
                                  std::vector<Page *> &held) -> Page * {
  for (;;) {
    root_latch_.lock();
    page_id_t root_id = root_page_id_;
    if (root_id == INVALID_PAGE_ID) {
      root_latch_.unlock();
      return nullptr;
    }
    Page *page = buffer_pool_manager_->FetchPage(root_id);
    root_latch_.unlock();
    if (page == nullptr) {
      continue;
    }

    if (op == OpType::kSearch) {
      page->RLatch();
    } else {
      page->WLatch();
    }

    // Once the root page is latched, no other thread can replace or delete it
    // (both root split and root collapse need its W latch). If the root id
    // changed while we were waiting for the latch, our captured root is stale:
    // release it and restart from the current root.
    root_latch_.lock();
    bool still_root = (root_page_id_ == root_id);
    root_latch_.unlock();
    if (!still_root) {
      if (op == OpType::kSearch) {
        page->RUnlatch();
      } else {
        page->WUnlatch();
      }
      buffer_pool_manager_->UnpinPage(root_id, false);
      continue;
    }

    held.push_back(page);
    if (transaction != nullptr) {
      transaction->AddIntoPageSet(page);
    }

    auto *node = reinterpret_cast<BPlusTreePage *>(page->GetData());

    while (!node->IsLeafPage()) {
      auto *internal = reinterpret_cast<InternalPage *>(page->GetData());
      int child_idx = internal->Lookup(key, comparator_);
      page_id_t child_id = internal->ValueAt(child_idx);

      Page *child_page = buffer_pool_manager_->FetchPage(child_id);
      if (op == OpType::kSearch) {
        child_page->RLatch();
      } else {
        child_page->WLatch();
      }
      held.push_back(child_page);
      if (transaction != nullptr) {
        transaction->AddIntoPageSet(child_page);
      }

      auto *child_node = reinterpret_cast<BPlusTreePage *>(child_page->GetData());
      bool safe = false;
      if (op == OpType::kSearch) {
        // Read crabbing: parent R latch can be dropped once child R is held.
        safe = true;
      } else if (op == OpType::kInsert) {
        safe = InsertSafe(child_node);
      } else {
        // Deletion: child loses at most one entry when a merge below
        // propagates upward, so size > min guarantees no underflow at child.
        safe = child_node->GetSize() > child_node->GetMinSize();
      }
      if (safe) {
        ReleaseAncestors(child_page, transaction, held, op != OpType::kSearch);
      }

      page = child_page;
      node = child_node;
    }

    // The leaf itself is the last page on the path; if it is safe, all
    // remaining ancestors can be released as well.
    if (op == OpType::kInsert) {
      if (InsertSafe(node)) {
        ReleaseAncestors(page, transaction, held, true);
      }
    } else if (op == OpType::kDelete) {
      if (!node->IsRootPage() && node->GetSize() > node->GetMinSize()) {
        ReleaseAncestors(page, transaction, held, true);
      }
    }

    return page;
  }
}

INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::ReleaseAncestors(Page *last, Transaction *transaction, std::vector<Page *> &held, bool write) {
  bool released_any = false;
  while (!held.empty() && held.front() != last) {
    Page *ancestor = held.front();
    if (write) {
      ancestor->WUnlatch();
    } else {
      ancestor->RUnlatch();
    }
    buffer_pool_manager_->UnpinPage(ancestor->GetPageId(), false);
    held.erase(held.begin());
    released_any = true;
  }
  if (released_any && transaction != nullptr) {
    transaction->GetPageSet()->clear();
    for (auto *p : held) {
      transaction->AddIntoPageSet(p);
    }
  }
}

INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::ReleaseHeld(Transaction *transaction, std::vector<Page *> &held, bool write) {
  for (auto *p : held) {
    if (write) {
      p->WUnlatch();
    } else {
      p->RUnlatch();
    }
    buffer_pool_manager_->UnpinPage(p->GetPageId(), write);
  }
  held.clear();
  if (transaction != nullptr) {
    transaction->GetPageSet()->clear();
  }
}

INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::FindHeldPage(const std::vector<Page *> &held, page_id_t page_id) -> Page * {
  for (auto *p : held) {
    if (p->GetPageId() == page_id) {
      return p;
    }
  }
  return nullptr;
}

INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::FetchChildForRewrite(page_id_t child_id, std::vector<Page *> &held, bool &latched) -> Page * {
  Page *child = buffer_pool_manager_->FetchPage(child_id);
  // If the current thread already W-latches this page along its descent path,
  // latching again would self-deadlock; ReleaseHeld owns that latch.
  if (FindHeldPage(held, child_id) != nullptr) {
    latched = false;
  } else {
    child->WLatch();
    latched = true;
  }
  return child;
}

INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::DropPage(Page *page, std::vector<Page *> &held) {
  page_id_t pid = page->GetPageId();
  // Remove from the tracked set first so ReleaseHeld never touches it again.
  for (auto it = held.begin(); it != held.end(); ++it) {
    if ((*it)->GetPageId() == pid) {
      held.erase(it);
      break;
    }
  }
  page->WUnlatch();
  buffer_pool_manager_->UnpinPage(pid, true);
  buffer_pool_manager_->DeletePage(pid);
}

/*****************************************************************************
 * SPLIT
 *****************************************************************************/
INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::SplitLeaf(Page *leaf_page, Page *&new_page, KeyType &sep, std::vector<Page *> &held) {
  auto *old_leaf = reinterpret_cast<LeafPage *>(leaf_page->GetData());
  page_id_t new_page_id;
  new_page = buffer_pool_manager_->NewPage(&new_page_id);
  // A freshly created sibling is not yet reachable by other threads through
  // the parent; latch it anyway and let ReleaseHeld manage its pin/unlock.
  new_page->WLatch();
  auto *new_leaf = reinterpret_cast<LeafPage *>(new_page->GetData());
  new_leaf->Init(new_page_id, old_leaf->GetParentPageId(), leaf_max_size_);
  old_leaf->MoveHalfTo(new_leaf);
  sep = new_leaf->KeyAt(0);
  held.push_back(new_page);
}

INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::SplitInternal(Page *internal_page, Page *&new_page, KeyType &sep,
                                   std::vector<Page *> &held) {
  auto *old_node = reinterpret_cast<InternalPage *>(internal_page->GetData());
  page_id_t new_page_id;
  new_page = buffer_pool_manager_->NewPage(&new_page_id);
  new_page->WLatch();
  auto *new_node = reinterpret_cast<InternalPage *>(new_page->GetData());
  new_node->Init(new_page_id, old_node->GetParentPageId(), internal_max_size_);
  old_node->MoveHalfTo(new_node, buffer_pool_manager_);
  sep = new_node->KeyAt(0);
  held.push_back(new_page);
}

/*****************************************************************************
 * INSERT INTO PARENT (split propagation)
 *****************************************************************************/
INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::InsertIntoParent(Page *old_page, Page *new_page, const KeyType &key,
                                      std::vector<Page *> &held) {
  auto *old_node = reinterpret_cast<BPlusTreePage *>(old_page->GetData());
  auto *new_node = reinterpret_cast<BPlusTreePage *>(new_page->GetData());

  if (old_node->IsRootPage()) {
    page_id_t root_id;
    Page *root_page = buffer_pool_manager_->NewPage(&root_id);
    root_page->WLatch();
    auto *root = reinterpret_cast<InternalPage *>(root_page->GetData());
    root->Init(root_id, INVALID_PAGE_ID, internal_max_size_);
    root->SetValueAt(0, old_node->GetPageId());
    root->IncreaseSize(1);
    root->InsertAt(1, key, new_node->GetPageId());
    old_node->SetParentPageId(root_id);
    new_node->SetParentPageId(root_id);

    {
      std::lock_guard<std::mutex> guard(root_latch_);
      root_page_id_ = root_id;
      UpdateRootPageId(0);
    }
    held.push_back(root_page);
    return;
  }

  page_id_t parent_id = old_node->GetParentPageId();
  // While propagating a split, the parent is guaranteed to be among the
  // retained W-latched ancestors (the child was "unsafe" during descent).
  Page *parent_page = FindHeldPage(held, parent_id);
  assert(parent_page != nullptr && "split propagation requires a latched parent");
  if (parent_page == nullptr) {
    return;
  }
  auto *parent = reinterpret_cast<InternalPage *>(parent_page->GetData());

  int idx = -1;
  for (int i = 0; i < parent->GetSize(); ++i) {
    if (parent->ValueAt(i) == old_node->GetPageId()) {
      idx = i;
      break;
    }
  }
  assert(idx != -1);
  if (idx == -1) {
    return;
  }
  parent->InsertAt(idx + 1, key, new_node->GetPageId());
  new_node->SetParentPageId(parent_id);

  if (parent->GetSize() >= parent->GetMaxSize()) {
    Page *split_new = nullptr;
    KeyType sep{};
    SplitInternal(parent_page, split_new, sep, held);
    InsertIntoParent(parent_page, split_new, sep, held);
  }
}

/*****************************************************************************
 * DELETE REBALANCING
 *****************************************************************************/
INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::CoalesceOrRedistribute(Page *node_page, std::vector<Page *> &held) {
  auto *node = reinterpret_cast<BPlusTreePage *>(node_page->GetData());

  if (node->IsRootPage()) {
    if (node->IsLeafPage()) {
      if (node->GetSize() == 0) {
        {
          std::lock_guard<std::mutex> guard(root_latch_);
          root_page_id_ = INVALID_PAGE_ID;
          UpdateRootPageId(0);
        }
        DropPage(node_page, held);
      }
      return;
    }
    auto *root = reinterpret_cast<InternalPage *>(node);
    if (root->GetSize() == 0) {
      {
        std::lock_guard<std::mutex> guard(root_latch_);
        root_page_id_ = INVALID_PAGE_ID;
        UpdateRootPageId(0);
      }
      DropPage(node_page, held);
    } else if (root->GetSize() == 1) {
      page_id_t child_id = root->ValueAt(0);
      bool child_latched = false;
      Page *child_page = FetchChildForRewrite(child_id, held, child_latched);
      reinterpret_cast<BPlusTreePage *>(child_page->GetData())->SetParentPageId(INVALID_PAGE_ID);
      {
        std::lock_guard<std::mutex> guard(root_latch_);
        root_page_id_ = child_id;
        UpdateRootPageId(0);
      }
      if (child_latched) {
        child_page->WUnlatch();
      }
      buffer_pool_manager_->UnpinPage(child_id, true);
      DropPage(node_page, held);
    }
    return;
  }

  page_id_t parent_id = node->GetParentPageId();
  Page *parent_page = FindHeldPage(held, parent_id);
  assert(parent_page != nullptr && "coalesce requires a latched parent");
  if (parent_page == nullptr) {
    return;
  }
  auto *parent = reinterpret_cast<InternalPage *>(parent_page->GetData());

  int node_idx = -1;
  for (int i = 0; i < parent->GetSize(); ++i) {
    if (parent->ValueAt(i) == node->GetPageId()) {
      node_idx = i;
      break;
    }
  }
  assert(node_idx != -1);
  if (node_idx == -1) {
    return;
  }

  // An entirely empty node is simply removed from its parent; there is no
  // content to merge and (for internal nodes) no valid separator key to push
  // down. Removing it may leave the parent underfull, so propagate upward.
  if (node->GetSize() == 0) {
    parent->RemoveAt(node_idx);
    DropPage(node_page, held);
    if (parent->IsRootPage()) {
      if (parent->GetSize() == 0 ||
          (!parent->IsLeafPage() && reinterpret_cast<InternalPage *>(parent)->GetSize() == 1)) {
        CoalesceOrRedistribute(parent_page, held);
      }
    } else if (parent->GetSize() < parent->GetMinSize()) {
      CoalesceOrRedistribute(parent_page, held);
    }
    return;
  }

  int sib_idx;
  bool node_is_left;
  if (node_idx + 1 < parent->GetSize()) {
    sib_idx = node_idx + 1;
    node_is_left = true;
  } else {
    sib_idx = node_idx - 1;
    node_is_left = false;
  }

  if (sib_idx < 0 || sib_idx >= parent->GetSize()) {
    // `node` is the only child of `parent` (possible when internal_max_size
    // is small enough that a non-root internal node may hold a single child).
    // Empty nodes were already removed above; a non-empty underfull node can
    // safely remain as-is since there is no sibling to rebalance with.
    return;
  }

  page_id_t sibling_id = parent->ValueAt(sib_idx);
  // A sibling is normally an adjacent off-path node. If it is already
  // retained in `held`, its latch/pin are owned by ReleaseHeld and we must
  // neither re-latch nor add a second Fetch pin.
  Page *sib_page = FindHeldPage(held, sibling_id);
  bool sibling_owned_by_held = (sib_page != nullptr);
  if (!sibling_owned_by_held) {
    sib_page = buffer_pool_manager_->FetchPage(sibling_id);
    // Acquired while holding the parent W latch (parent-before-child order),
    // so no lock-ordering cycle is possible.
    sib_page->WLatch();
  }
  auto *sibling = reinterpret_cast<BPlusTreePage *>(sib_page->GetData());

  // A merged node must remain strictly below the split threshold: insertion
  // splits a node as soon as its size reaches GetMaxSize().
  if (node->GetSize() + sibling->GetSize() < node->GetMaxSize()) {
    // Coalesce merges into the left page and DropPage()s the right one.
    Coalesce(parent_page, node_page, sib_page, node_is_left, held);
    if (!node_is_left && !sibling_owned_by_held) {
      // node was the dropped right page; the surviving left sibling was a
      // temporary Fetch and must be released here.
      sib_page->WUnlatch();
      buffer_pool_manager_->UnpinPage(sibling_id, true);
    }
  } else {
    Redistribute(parent_page, node_page, sib_page, node_idx, sib_idx, held);
    if (!sibling_owned_by_held) {
      sib_page->WUnlatch();
      buffer_pool_manager_->UnpinPage(sibling_id, true);
    }
  }

  // Propagate underflow up the internal tree.
  auto *parent_node = reinterpret_cast<BPlusTreePage *>(parent_page->GetData());
  if (parent_node->IsRootPage()) {
    if (!parent_node->IsLeafPage() &&
        reinterpret_cast<InternalPage *>(parent_page->GetData())->GetSize() == 1) {
      CoalesceOrRedistribute(parent_page, held);
    }
  } else if (parent_node->GetSize() < parent_node->GetMinSize()) {
    CoalesceOrRedistribute(parent_page, held);
  }
}

INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::Coalesce(Page *parent_page, Page *node_page, Page *sib_page, bool node_is_left,
                              std::vector<Page *> &held) {
  auto *parent = reinterpret_cast<InternalPage *>(parent_page->GetData());

  Page *keep_page = node_is_left ? node_page : sib_page;
  Page *drop_page = node_is_left ? sib_page : node_page;
  auto *keep = reinterpret_cast<BPlusTreePage *>(keep_page->GetData());
  auto *drop = reinterpret_cast<BPlusTreePage *>(drop_page->GetData());

  if (keep->IsLeafPage()) {
    auto *keep_leaf = reinterpret_cast<LeafPage *>(keep);
    auto *drop_leaf = reinterpret_cast<LeafPage *>(drop);
    int start = keep_leaf->GetSize();
    for (int i = 0; i < drop_leaf->GetSize(); ++i) {
      keep_leaf->PairAt(start + i) = drop_leaf->PairAt(i);
    }
    keep_leaf->IncreaseSize(drop_leaf->GetSize());
    keep_leaf->SetNextPageId(drop_leaf->GetNextPageId());
  } else {
    auto *keep_int = reinterpret_cast<InternalPage *>(keep);
    auto *drop_int = reinterpret_cast<InternalPage *>(drop);

    int keep_idx = -1;
    int drop_idx = -1;
    for (int i = 0; i < parent->GetSize(); ++i) {
      if (parent->ValueAt(i) == keep->GetPageId()) {
        keep_idx = i;
      }
      if (parent->ValueAt(i) == drop->GetPageId()) {
        drop_idx = i;
      }
    }
    int sep_idx = std::max(keep_idx, drop_idx);
    KeyType sep_key = parent->KeyAt(sep_idx);

    // Push the separator key down, then append the dropped children.
    keep_int->PairAt(keep_int->GetSize()) = {sep_key, drop_int->ValueAt(0)};
    keep_int->IncreaseSize(1);
    for (int i = 1; i < drop_int->GetSize(); ++i) {
      keep_int->PairAt(keep_int->GetSize()) = drop_int->PairAt(i);
      keep_int->IncreaseSize(1);
    }
    for (int i = 0; i < drop_int->GetSize(); ++i) {
      bool fresh_latch = false;
      Page *child = FetchChildForRewrite(drop_int->ValueAt(i), held, fresh_latch);
      reinterpret_cast<BPlusTreePage *>(child->GetData())->SetParentPageId(keep->GetPageId());
      if (fresh_latch) {
        child->WUnlatch();
      }
      buffer_pool_manager_->UnpinPage(child->GetPageId(), true);
    }
  }

  int drop_idx = -1;
  for (int i = 0; i < parent->GetSize(); ++i) {
    if (parent->ValueAt(i) == drop->GetPageId()) {
      drop_idx = i;
      break;
    }
  }
  assert(drop_idx != -1);
  if (drop_idx == -1) {
    return;
  }
  parent->RemoveAt(drop_idx);

  // Release latches/pins and physically delete the merged-away page.
  DropPage(drop_page, held);
}

INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::Redistribute(Page *parent_page, Page *node_page, Page *sib_page, int node_idx, int sib_idx,
                                  std::vector<Page *> &held) {
  auto *parent = reinterpret_cast<InternalPage *>(parent_page->GetData());
  auto *node = reinterpret_cast<BPlusTreePage *>(node_page->GetData());
  auto *sib = reinterpret_cast<BPlusTreePage *>(sib_page->GetData());
  bool node_is_left = node_idx < sib_idx;

  if (node->IsLeafPage()) {
    auto *node_leaf = reinterpret_cast<LeafPage *>(node);
    auto *sib_leaf = reinterpret_cast<LeafPage *>(sib);
    if (node_is_left) {
      // Borrow the right sibling's first entry.
      node_leaf->PairAt(node_leaf->GetSize()) = sib_leaf->PairAt(0);
      node_leaf->IncreaseSize(1);
      sib_leaf->RemoveAt(0);
      // The separator of the right sibling is its new minimum key.
      parent->SetKeyAt(sib_idx, sib_leaf->KeyAt(0));
    } else {
      // Borrow the left sibling's last entry.
      int last = sib_leaf->GetSize() - 1;
      for (int i = node_leaf->GetSize(); i > 0; --i) {
        node_leaf->PairAt(i) = node_leaf->PairAt(i - 1);
      }
      node_leaf->PairAt(0) = sib_leaf->PairAt(last);
      node_leaf->IncreaseSize(1);
      sib_leaf->RemoveAt(last);
      // The separator of this node is its new minimum key.
      parent->SetKeyAt(node_idx, node_leaf->KeyAt(0));
    }
  } else {
    auto *node_int = reinterpret_cast<InternalPage *>(node);
    auto *sib_int = reinterpret_cast<InternalPage *>(sib);
    if (node_is_left) {
      // Parent separator moves down to node; sibling's first child moves over.
      KeyType sep = parent->KeyAt(sib_idx);
      page_id_t child_id = sib_int->ValueAt(0);
      node_int->PairAt(node_int->GetSize()) = {sep, child_id};
      node_int->IncreaseSize(1);
      bool borrowed_latched = false;
      Page *borrowed = FetchChildForRewrite(child_id, held, borrowed_latched);
      reinterpret_cast<BPlusTreePage *>(borrowed->GetData())->SetParentPageId(node->GetPageId());
      if (borrowed_latched) {
        borrowed->WUnlatch();
      }
      buffer_pool_manager_->UnpinPage(child_id, true);
      sib_int->RemoveAt(0);
      // After RemoveAt(0), KeyAt(0) numerically holds the new minimum key of
      // the sibling's first child.
      parent->SetKeyAt(sib_idx, sib_int->KeyAt(0));
    } else {
      // Borrow the left sibling's last child; its minimum key is KeyAt(last).
      int last = sib_int->GetSize() - 1;
      KeyType borrowed_key = sib_int->KeyAt(last);
      page_id_t borrowed_child = sib_int->ValueAt(last);
      for (int i = node_int->GetSize(); i > 0; --i) {
        node_int->PairAt(i) = node_int->PairAt(i - 1);
      }
      node_int->PairAt(0) = {borrowed_key, borrowed_child};
      node_int->IncreaseSize(1);
      parent->SetKeyAt(node_idx, borrowed_key);
      bool borrowed_latched = false;
      Page *borrowed = FetchChildForRewrite(borrowed_child, held, borrowed_latched);
      reinterpret_cast<BPlusTreePage *>(borrowed->GetData())->SetParentPageId(node->GetPageId());
      if (borrowed_latched) {
        borrowed->WUnlatch();
      }
      buffer_pool_manager_->UnpinPage(borrowed_child, true);
      sib_int->RemoveAt(last);
    }
  }
}

/*****************************************************************************
 * FILE HELPERS
 *****************************************************************************/
INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::InsertFromFile(const std::string &file_name, Transaction *transaction) {
  int64_t key;
  std::ifstream input(file_name);
  while (input) {
    input >> key;
    KeyType index_key;
    index_key.SetFromInteger(key);
    RID rid(key);
    Insert(index_key, rid, transaction);
  }
}

INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::RemoveFromFile(const std::string &file_name, Transaction *transaction) {
  int64_t key;
  std::ifstream input(file_name);
  while (input) {
    input >> key;
    KeyType index_key;
    index_key.SetFromInteger(key);
    Remove(index_key, transaction);
  }
}

/**
 * This method is used for debug only, You don't need to modify
 */
INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::Draw(BufferPoolManager *bpm, const std::string &outf) {
  if (IsEmpty()) {
    LOG_WARN("Draw an empty tree");
    return;
  }
  std::ofstream out(outf);
  out << "digraph G {" << std::endl;
  page_id_t root_id;
  {
    std::lock_guard<std::mutex> guard(root_latch_);
    root_id = root_page_id_;
  }
  ToGraph(reinterpret_cast<BPlusTreePage *>(bpm->FetchPage(root_id)->GetData()), bpm, out);
  out << "}" << std::endl;
  out.flush();
  out.close();
}

INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::Print(BufferPoolManager *bpm) {
  if (IsEmpty()) {
    LOG_WARN("Print an empty tree");
    return;
  }
  page_id_t root_id;
  {
    std::lock_guard<std::mutex> guard(root_latch_);
    root_id = root_page_id_;
  }
  ToString(reinterpret_cast<BPlusTreePage *>(bpm->FetchPage(root_id)->GetData()), bpm);
}

INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::ToGraph(BPlusTreePage *page, BufferPoolManager *bpm, std::ofstream &out) const {
  std::string leaf_prefix("LEAF_");
  std::string internal_prefix("INT_");
  if (page->IsLeafPage()) {
    auto *leaf = reinterpret_cast<LeafPage *>(page);
    out << leaf_prefix << leaf->GetPageId();
    out << "[shape=plain color=green ";
    out << "label=<<TABLE BORDER=\"0\" CELLBORDER=\"1\" CELLSPACING=\"0\" CELLPADDING=\"4\">\n";
    out << "<TR><TD COLSPAN=\"" << leaf->GetSize() << "\">P=" << leaf->GetPageId() << "</TD></TR>\n";
    out << "<TR><TD COLSPAN=\"" << leaf->GetSize() << "\">"
        << "max_size=" << leaf->GetMaxSize() << ",min_size=" << leaf->GetMinSize() << ",size=" << leaf->GetSize()
        << "</TD></TR>\n";
    out << "<TR>";
    for (int i = 0; i < leaf->GetSize(); i++) {
      out << "<TD>" << leaf->KeyAt(i) << "</TD>\n";
    }
    out << "</TR>";
    out << "</TABLE>>];\n";
    if (leaf->GetNextPageId() != INVALID_PAGE_ID) {
      out << leaf_prefix << leaf->GetPageId() << " -> " << leaf_prefix << leaf->GetNextPageId() << ";\n";
      out << "{rank=same " << leaf_prefix << leaf->GetPageId() << " " << leaf_prefix << leaf->GetNextPageId()
          << "};\n";
    }
    if (leaf->GetParentPageId() != INVALID_PAGE_ID) {
      out << internal_prefix << leaf->GetParentPageId() << ":p" << leaf->GetPageId() << " -> " << leaf_prefix
          << leaf->GetPageId() << ";\n";
    }
  } else {
    auto *inner = reinterpret_cast<InternalPage *>(page);
    out << internal_prefix << inner->GetPageId();
    out << "[shape=plain color=pink ";
    out << "label=<<TABLE BORDER=\"0\" CELLBORDER=\"1\" CELLSPACING=\"0\" CELLPADDING=\"4\">\n";
    out << "<TR><TD COLSPAN=\"" << inner->GetSize() << "\">P=" << inner->GetPageId() << "</TD></TR>\n";
    out << "<TR><TD COLSPAN=\"" << inner->GetSize() << "\">"
        << "max_size=" << inner->GetMaxSize() << ",min_size=" << inner->GetMinSize() << ",size=" << inner->GetSize()
        << "</TD></TR>\n";
    out << "<TR>";
    for (int i = 0; i < inner->GetSize(); i++) {
      out << "<TD PORT=\"p" << inner->ValueAt(i) << "\">";
      if (i > 0) {
        out << inner->KeyAt(i);
      } else {
        out << " ";
      }
      out << "</TD>\n";
    }
    out << "</TR>";
    out << "</TABLE>>];\n";
    if (inner->GetParentPageId() != INVALID_PAGE_ID) {
      out << internal_prefix << inner->GetParentPageId() << ":p" << inner->GetPageId() << " -> " << internal_prefix
          << inner->GetPageId() << ";\n";
    }
    for (int i = 0; i < inner->GetSize(); i++) {
      auto child_page = reinterpret_cast<BPlusTreePage *>(bpm->FetchPage(inner->ValueAt(i))->GetData());
      ToGraph(child_page, bpm, out);
      if (i > 0) {
        auto sibling_page = reinterpret_cast<BPlusTreePage *>(bpm->FetchPage(inner->ValueAt(i - 1))->GetData());
        if (!sibling_page->IsLeafPage() && !child_page->IsLeafPage()) {
          out << "{rank=same " << internal_prefix << sibling_page->GetPageId() << " " << internal_prefix
              << child_page->GetPageId() << "};\n";
        }
        bpm->UnpinPage(sibling_page->GetPageId(), false);
      }
    }
  }
  bpm->UnpinPage(page->GetPageId(), false);
}

INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::ToString(BPlusTreePage *page, BufferPoolManager *bpm) const {
  if (page->IsLeafPage()) {
    auto *leaf = reinterpret_cast<LeafPage *>(page);
    std::cout << "Leaf Page: " << leaf->GetPageId() << " parent: " << leaf->GetParentPageId()
              << " next: " << leaf->GetNextPageId() << std::endl;
    for (int i = 0; i < leaf->GetSize(); i++) {
      std::cout << leaf->KeyAt(i) << ",";
    }
    std::cout << std::endl;
    std::cout << std::endl;
  } else {
    auto *internal = reinterpret_cast<InternalPage *>(page);
    std::cout << "Internal Page: " << internal->GetPageId() << " parent: " << internal->GetParentPageId()
              << std::endl;
    for (int i = 0; i < internal->GetSize(); i++) {
      std::cout << internal->KeyAt(i) << ": " << internal->ValueAt(i) << ",";
    }
    std::cout << std::endl;
    std::cout << std::endl;
    for (int i = 0; i < internal->GetSize(); i++) {
      ToString(reinterpret_cast<BPlusTreePage *>(bpm->FetchPage(internal->ValueAt(i))->GetData()), bpm);
    }
  }
  bpm->UnpinPage(page->GetPageId(), false);
}

template class BPlusTree<GenericKey<4>, RID, GenericComparator<4>>;
template class BPlusTree<GenericKey<8>, RID, GenericComparator<8>>;
template class BPlusTree<GenericKey<16>, RID, GenericComparator<16>>;
template class BPlusTree<GenericKey<32>, RID, GenericComparator<32>>;
template class BPlusTree<GenericKey<64>, RID, GenericComparator<64>>;

}  // namespace bustub
