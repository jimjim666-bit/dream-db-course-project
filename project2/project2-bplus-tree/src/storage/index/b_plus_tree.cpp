#include <algorithm>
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
      internal_max_size_(internal_max_size) {}

/*
 * Helper function to decide whether current b+tree is empty
 */
INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::IsEmpty() const -> bool { return root_page_id_ == INVALID_PAGE_ID; }

/*****************************************************************************
 * SEARCH
 *****************************************************************************/
/*
 * Return the only value that associated with input key
 * This method is used for point query
 * @return : true means key exists
 */
INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::GetValue(const KeyType &key, std::vector<ValueType> *result, Transaction *transaction) -> bool {
  if (IsEmpty()) {
    return false;
  }
  std::vector<Page *> held;
  Page *leaf_page = FindLeafPage(key, OpType::kSearch, transaction, held);
  if (leaf_page == nullptr) {
    ReleaseAllLocks(transaction, held, false);
    return false;
  }
  auto *leaf = reinterpret_cast<LeafPage *>(leaf_page->GetData());
  int idx = leaf->Lookup(key, comparator_);
  bool found = false;
  if (idx != -1) {
    result->push_back(leaf->ValueAt(idx));
    found = true;
  }
  ReleaseAllLocks(transaction, held, false);
  return found;
}

/*****************************************************************************
 * INSERTION
 *****************************************************************************/
/*
 * Insert constant key & value pair into b+ tree
 * if current tree is empty, start new tree, update root page id and insert
 * entry, otherwise insert into leaf page.
 * @return: since we only support unique key, if user try to insert duplicate
 * keys return false, otherwise return true.
 */
INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::Insert(const KeyType &key, const ValueType &value, Transaction *transaction) -> bool {
  for (;;) {
    // Empty-tree creation is serialized on root_latch_ and double-checked so
    // two threads can never create competing roots.
    root_latch_.lock();
    if (root_page_id_ == INVALID_PAGE_ID) {
      page_id_t root_id;
      Page *root_page = buffer_pool_manager_->NewPage(&root_id);
      if (root_page == nullptr) {
        root_latch_.unlock();
        return false;
      }
      auto *root_leaf = reinterpret_cast<LeafPage *>(root_page->GetData());
      root_leaf->Init(root_id, INVALID_PAGE_ID, leaf_max_size_);
      root_leaf->Insert(key, value, comparator_);
      root_page_id_ = root_id;
      root_latch_.unlock();
      UpdateRootPageId(1);
      buffer_pool_manager_->UnpinPage(root_id, true);
      return true;
    }
    root_latch_.unlock();

    std::vector<Page *> held;
    Page *leaf_page = FindLeafPage(key, OpType::kInsert, transaction, held);
    if (leaf_page == nullptr) {
      // Root collapsed / swapped concurrently; restart from the current root.
      ReleaseAllLocks(transaction, held, true);
      continue;
    }
    auto *leaf = reinterpret_cast<LeafPage *>(leaf_page->GetData());

    if (!leaf->Insert(key, value, comparator_)) {
      ReleaseAllLocks(transaction, held, true);
      return false;
    }
    if (leaf->GetSize() >= leaf->GetMaxSize()) {
      Page *new_page = nullptr;
      KeyType sep{};
      SplitLeaf(leaf_page, new_page, sep);
      InsertIntoParent(leaf_page, new_page, sep, transaction);
    }
    ReleaseAllLocks(transaction, held, true);
    return true;
  }
}

/*****************************************************************************
 * REMOVE
 *****************************************************************************/
/*
 * Delete key & value pair associated with input key
 * If current tree is empty, return immediately.
 * If not, User needs to first find the right leaf page as deletion target, then
 * delete entry from leaf page. Remember to deal with redistribute or merge if
 * necessary.
 */
INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::Remove(const KeyType &key, Transaction *transaction) {
  if (IsEmpty()) {
    return;
  }
  std::vector<Page *> held;
  Page *leaf_page = FindLeafPage(key, OpType::kDelete, transaction, held);
  if (leaf_page == nullptr) {
    ReleaseAllLocks(transaction, held, true);
    return;
  }
  auto *leaf = reinterpret_cast<LeafPage *>(leaf_page->GetData());
  int idx = leaf->Lookup(key, comparator_);
  if (idx == -1) {
    ReleaseAllLocks(transaction, held, true);
    return;
  }
  leaf->RemoveAt(idx);

  if (leaf->IsRootPage()) {
    // A root leaf that became empty is deleted and the tree is empty again.
    if (leaf->GetSize() == 0) {
      page_id_t old_root = leaf->GetPageId();
      {
        std::lock_guard<std::mutex> g(root_latch_);
        root_page_id_ = INVALID_PAGE_ID;
      }
      buffer_pool_manager_->DeletePage(old_root);
    }
  } else if (leaf->GetSize() < leaf->GetMinSize()) {
    CoalesceOrRedistribute(leaf_page, transaction);
  }
  ReleaseAllLocks(transaction, held, true);
}

/*****************************************************************************
 * INDEX ITERATOR
 *****************************************************************************/
/*
 * Input parameter is void, find the leftmost leaf page first, then construct
 * index iterator
 * @return : index iterator
 */
INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::Begin() -> INDEXITERATOR_TYPE {
  if (IsEmpty()) {
    return INDEXITERATOR_TYPE();
  }
  root_latch_.lock();
  Page *page = buffer_pool_manager_->FetchPage(root_page_id_);
  root_latch_.unlock();
  auto *node = reinterpret_cast<BPlusTreePage *>(page->GetData());
  while (!node->IsLeafPage()) {
    auto *internal = reinterpret_cast<InternalPage *>(page->GetData());
    page_id_t child_id = internal->ValueAt(0);
    buffer_pool_manager_->UnpinPage(page->GetPageId(), false);
    page = buffer_pool_manager_->FetchPage(child_id);
    node = reinterpret_cast<BPlusTreePage *>(page->GetData());
  }
  return INDEXITERATOR_TYPE(page, 0, buffer_pool_manager_);
}

/*
 * Input parameter is low key, find the leaf page that contains the input key
 * first, then construct index iterator
 * @return : index iterator
 */
INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::Begin(const KeyType &key) -> INDEXITERATOR_TYPE {
  if (IsEmpty()) {
    return INDEXITERATOR_TYPE();
  }
  std::vector<Page *> held;
  Page *leaf_page = FindLeafPage(key, OpType::kSearch, nullptr, held);
  if (leaf_page == nullptr) {
    return INDEXITERATOR_TYPE();
  }
  auto *leaf = reinterpret_cast<LeafPage *>(leaf_page->GetData());
  int idx = leaf->Lookup(key, comparator_);
  if (idx == -1) {
    idx = 0;
  }
  // The iterator owns only the pin; release the leaf R latch acquired during
  // traversal so it is not leaked (iterator destructor unpins the page).
  leaf_page->RUnlatch();
  held.clear();
  return INDEXITERATOR_TYPE(leaf_page, idx, buffer_pool_manager_);
}

/*
 * Input parameter is void, construct an index iterator representing the end
 * of the key/value pair in the leaf node
 * @return : index iterator
 */
INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::End() -> INDEXITERATOR_TYPE { return INDEXITERATOR_TYPE(); }

/**
 * @return Page id of the root of this tree
 */
INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::GetRootPageId() -> page_id_t { return root_page_id_; }

/*****************************************************************************
 * UTILITIES AND DEBUG
 *****************************************************************************/
/*
 * Update/Insert root page id in header page(where page_id = 0, header_page is
 * defined under include/page/header_page.h)
 * Call this method everytime root page id is changed.
 * @parameter: insert_record      default value is false. When set to true,
 * insert a record <index_name, root_page_id> into header page instead of
 * updating it.
 */
INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::UpdateRootPageId(int insert_record) {
  auto *header_page = static_cast<HeaderPage *>(buffer_pool_manager_->FetchPage(HEADER_PAGE_ID));
  if (insert_record != 0) {
    // create a new record<index_name + root_page_id> in header_page
    header_page->InsertRecord(index_name_, root_page_id_);
  } else {
    // update root_page_id in header page
    header_page->UpdateRecord(index_name_, root_page_id_);
  }
  buffer_pool_manager_->UnpinPage(HEADER_PAGE_ID, true);
}

INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::FindLeafPage(const KeyType &key, OpType op, Transaction *transaction,
                                  std::vector<Page *> &held) -> Page * {
  Page *page = nullptr;
  page_id_t root_id = INVALID_PAGE_ID;

  // Acquire the root latch and verify the root generation after taking the
  // page latch. If a concurrent root split/root collapse changed root_page_id_
  // in the meantime, drop everything and try the current root again. Once the
  // root page latch is held and the generation matches, a root swap cannot
  // happen until we release it (the swapper needs that same root write latch).
  for (;;) {
    root_latch_.lock();
    root_id = root_page_id_;
    if (root_id == INVALID_PAGE_ID) {
      root_latch_.unlock();
      return nullptr;
    }
    page = buffer_pool_manager_->FetchPage(root_id);
    root_latch_.unlock();

    if (op == OpType::kSearch) {
      page->RLatch();
    } else {
      page->WLatch();
    }

    root_latch_.lock();
    bool still_root = (root_page_id_ == root_id);
    root_latch_.unlock();

    if (still_root) {
      break;
    }

    if (op == OpType::kSearch) {
      page->RUnlatch();
    } else {
      page->WUnlatch();
    }
    buffer_pool_manager_->UnpinPage(root_id, false);
  }

  auto *node = reinterpret_cast<BPlusTreePage *>(page->GetData());
  held.push_back(page);
  if (transaction != nullptr) {
    transaction->AddIntoPageSet(page);
  }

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

    // Read-only traversal: once the child is latched read, the parent can be released.
    if (op == OpType::kSearch) {
      page->RUnlatch();
      buffer_pool_manager_->UnpinPage(page->GetPageId(), false);
      held.erase(held.end() - 2);
      if (transaction != nullptr) {
        transaction->GetPageSet()->pop_front();
      }
    }

    page = child_page;
    node = reinterpret_cast<BPlusTreePage *>(child_page->GetData());
  }
  return page;
}

INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::StartNewTree(const KeyType &key, const ValueType &value, Transaction *transaction) {
  root_latch_.lock();
  Page *page = buffer_pool_manager_->NewPage(&root_page_id_);
  auto *leaf = reinterpret_cast<LeafPage *>(page->GetData());
  leaf->Init(root_page_id_, INVALID_PAGE_ID, leaf_max_size_);
  leaf->Insert(key, value, comparator_);
  root_latch_.unlock();
  UpdateRootPageId(1);
  buffer_pool_manager_->UnpinPage(root_page_id_, true);
}

INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::SplitLeaf(Page *leaf_page, Page *&new_page, KeyType &sep) {
  auto *old_leaf = reinterpret_cast<LeafPage *>(leaf_page->GetData());
  page_id_t new_page_id;
  new_page = buffer_pool_manager_->NewPage(&new_page_id);
  auto *new_leaf = reinterpret_cast<LeafPage *>(new_page->GetData());
  new_leaf->Init(new_page_id, old_leaf->GetParentPageId(), leaf_max_size_);
  old_leaf->MoveHalfTo(new_leaf);
  sep = new_leaf->KeyAt(0);
}

INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::SplitInternal(Page *internal_page, Page *&new_page, KeyType &sep) {
  auto *old_node = reinterpret_cast<InternalPage *>(internal_page->GetData());
  page_id_t new_page_id;
  new_page = buffer_pool_manager_->NewPage(&new_page_id);
  auto *new_node = reinterpret_cast<InternalPage *>(new_page->GetData());
  new_node->Init(new_page_id, old_node->GetParentPageId(), internal_max_size_);
  old_node->MoveHalfTo(new_node, buffer_pool_manager_);
  sep = new_node->KeyAt(0);
}

INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::InsertIntoParent(Page *old_page, Page *new_page, const KeyType &key, Transaction *transaction) {
  auto *old_node = reinterpret_cast<BPlusTreePage *>(old_page->GetData());
  auto *new_node = reinterpret_cast<BPlusTreePage *>(new_page->GetData());

  if (old_node->IsRootPage()) {
    page_id_t root_id;
    Page *root_page = buffer_pool_manager_->NewPage(&root_id);
    auto *root = reinterpret_cast<InternalPage *>(root_page->GetData());
    root->Init(root_id, INVALID_PAGE_ID, internal_max_size_);
    root->SetValueAt(0, old_node->GetPageId());
    root->IncreaseSize(1);
    root->InsertAt(1, key, new_node->GetPageId());
    old_node->SetParentPageId(root_id);
    new_node->SetParentPageId(root_id);
    root_latch_.lock();
    root_page_id_ = root_id;
    root_latch_.unlock();
    UpdateRootPageId(0);
    buffer_pool_manager_->UnpinPage(root_id, true);
  } else {
    Page *parent_page = buffer_pool_manager_->FetchPage(old_node->GetParentPageId());
    auto *parent = reinterpret_cast<InternalPage *>(parent_page->GetData());
    int idx = 0;
    for (int i = 0; i < parent->GetSize(); ++i) {
      if (parent->ValueAt(i) == old_node->GetPageId()) {
        idx = i;
        break;
      }
    }
    parent->InsertAt(idx + 1, key, new_node->GetPageId());
    new_node->SetParentPageId(old_node->GetParentPageId());

    if (parent->GetSize() >= parent->GetMaxSize()) {
      Page *split_new = nullptr;
      KeyType sep{};
      SplitInternal(parent_page, split_new, sep);
      InsertIntoParent(parent_page, split_new, sep, transaction);
    }
    buffer_pool_manager_->UnpinPage(parent_page->GetPageId(), true);
  }
  buffer_pool_manager_->UnpinPage(new_page->GetPageId(), true);
}

INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::CoalesceOrRedistribute(Page *node_page, Transaction *transaction) {
  auto *node = reinterpret_cast<BPlusTreePage *>(node_page->GetData());

  if (node->IsRootPage()) {
    // An internal root that ended up with a single child collapses into that child.
    if (!node->IsLeafPage()) {
      auto *root = reinterpret_cast<InternalPage *>(node);
      if (root->GetSize() == 1) {
        page_id_t child_id = root->ValueAt(0);
        Page *child_page = buffer_pool_manager_->FetchPage(child_id);
        reinterpret_cast<BPlusTreePage *>(child_page->GetData())->SetParentPageId(INVALID_PAGE_ID);
        root_latch_.lock();
        root_page_id_ = child_id;
        root_latch_.unlock();
        UpdateRootPageId(0);
        buffer_pool_manager_->UnpinPage(child_id, true);
        buffer_pool_manager_->DeletePage(node->GetPageId());
      }
    }
    return;
  }

  Page *parent_page = buffer_pool_manager_->FetchPage(node->GetParentPageId());
  auto *parent = reinterpret_cast<InternalPage *>(parent_page->GetData());

  int node_idx = 0;
  for (int i = 0; i < parent->GetSize(); ++i) {
    if (parent->ValueAt(i) == node->GetPageId()) {
      node_idx = i;
      break;
    }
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

  Page *sib_page = buffer_pool_manager_->FetchPage(parent->ValueAt(sib_idx));
  auto *sibling = reinterpret_cast<BPlusTreePage *>(sib_page->GetData());

  if (node->GetSize() + sibling->GetSize() <= node->GetMaxSize()) {
    Coalesce(parent_page, node_page, sib_page, node_is_left, transaction);
  } else {
    Redistribute(parent_page, node_page, sib_page, node_idx, sib_idx);
  }

  buffer_pool_manager_->UnpinPage(sib_page->GetPageId(), true);
  buffer_pool_manager_->UnpinPage(parent_page->GetPageId(), true);
}

INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::Coalesce(Page *parent_page, Page *node_page, Page *sib_page, bool node_is_left,
                              Transaction *transaction) {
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
      Page *child = buffer_pool_manager_->FetchPage(drop_int->ValueAt(i));
      reinterpret_cast<BPlusTreePage *>(child->GetData())->SetParentPageId(keep->GetPageId());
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
  parent->RemoveAt(drop_idx);
  buffer_pool_manager_->DeletePage(drop->GetPageId());

  if (!parent->IsRootPage() && parent->GetSize() < parent->GetMinSize()) {
    CoalesceOrRedistribute(parent_page, transaction);
  } else if (parent->IsRootPage() && !parent->IsLeafPage() &&
             reinterpret_cast<InternalPage *>(parent)->GetSize() == 1) {
    page_id_t child_id = reinterpret_cast<InternalPage *>(parent)->ValueAt(0);
    Page *child_page = buffer_pool_manager_->FetchPage(child_id);
    reinterpret_cast<BPlusTreePage *>(child_page->GetData())->SetParentPageId(INVALID_PAGE_ID);
    {
      std::lock_guard<std::mutex> g(root_latch_);
      root_page_id_ = child_id;
    }
    UpdateRootPageId(0);
    buffer_pool_manager_->UnpinPage(child_id, true);
    buffer_pool_manager_->DeletePage(parent->GetPageId());
  }
}

INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::Redistribute(Page *parent_page, Page *node_page, Page *sib_page, int node_idx, int sib_idx) {
  auto *parent = reinterpret_cast<InternalPage *>(parent_page->GetData());
  auto *node = reinterpret_cast<BPlusTreePage *>(node_page->GetData());
  auto *sib = reinterpret_cast<BPlusTreePage *>(sib_page->GetData());
  bool node_is_left = node_idx < sib_idx;

  if (node->IsLeafPage()) {
    auto *node_leaf = reinterpret_cast<LeafPage *>(node);
    auto *sib_leaf = reinterpret_cast<LeafPage *>(sib);
    if (node_is_left) {
      node_leaf->PairAt(node_leaf->GetSize()) = sib_leaf->PairAt(0);
      node_leaf->IncreaseSize(1);
      sib_leaf->RemoveAt(0);
      parent->SetKeyAt(sib_idx, node_leaf->KeyAt(node_leaf->GetSize() - 1));
    } else {
      int last = sib_leaf->GetSize() - 1;
      for (int i = node_leaf->GetSize(); i > 0; --i) {
        node_leaf->PairAt(i) = node_leaf->PairAt(i - 1);
      }
      node_leaf->PairAt(0) = sib_leaf->PairAt(last);
      node_leaf->IncreaseSize(1);
      sib_leaf->RemoveAt(last);
      parent->SetKeyAt(node_idx, sib_leaf->KeyAt(sib_leaf->GetSize() - 1));
    }
  } else {
    auto *node_int = reinterpret_cast<InternalPage *>(node);
    auto *sib_int = reinterpret_cast<InternalPage *>(sib);
    if (node_is_left) {
      // Parent separator moves down to node; sibling's first key moves up.
      node_int->PairAt(node_int->GetSize()) = {parent->KeyAt(sib_idx), sib_int->ValueAt(0)};
      node_int->IncreaseSize(1);
      Page *borrowed = buffer_pool_manager_->FetchPage(sib_int->ValueAt(0));
      reinterpret_cast<BPlusTreePage *>(borrowed->GetData())->SetParentPageId(node->GetPageId());
      buffer_pool_manager_->UnpinPage(borrowed->GetPageId(), true);
      sib_int->RemoveAt(0);
      parent->SetKeyAt(sib_idx, sib_int->KeyAt(0));
    } else {
      int last = sib_int->GetSize() - 1;
      for (int i = node_int->GetSize(); i > 0; --i) {
        node_int->PairAt(i) = node_int->PairAt(i - 1);
      }
      node_int->PairAt(0) = {parent->KeyAt(node_idx), sib_int->ValueAt(last)};
      node_int->IncreaseSize(1);
      Page *borrowed = buffer_pool_manager_->FetchPage(sib_int->ValueAt(last));
      reinterpret_cast<BPlusTreePage *>(borrowed->GetData())->SetParentPageId(node->GetPageId());
      buffer_pool_manager_->UnpinPage(borrowed->GetPageId(), true);
      sib_int->RemoveAt(last);
      parent->SetKeyAt(node_idx, sib_int->KeyAt(sib_int->GetSize() - 1));
    }
  }
}

INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::ReleaseAllLocks(Transaction *transaction, std::vector<Page *> &held, bool write) {
  for (auto *page : held) {
    if (write) {
      page->WUnlatch();
    } else {
      page->RUnlatch();
    }
    buffer_pool_manager_->UnpinPage(page->GetPageId(), write);
  }
  held.clear();
  if (transaction != nullptr) {
    transaction->GetPageSet()->clear();
  }
}

/*
 * This method is used for test only
 * Read data from file and insert one by one
 */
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
/*
 * This method is used for test only
 * Read data from file and remove one by one
 */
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
  ToGraph(reinterpret_cast<BPlusTreePage *>(bpm->FetchPage(root_page_id_)->GetData()), bpm, out);
  out << "}" << std::endl;
  out.flush();
  out.close();
}

/**
 * This method is used for debug only, You don't need to modify
 */
INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::Print(BufferPoolManager *bpm) {
  if (IsEmpty()) {
    LOG_WARN("Print an empty tree");
    return;
  }
  ToString(reinterpret_cast<BPlusTreePage *>(bpm->FetchPage(root_page_id_)->GetData()), bpm);
}

/**
 * This method is used for debug only, You don't need to modify
 * @tparam KeyType
 * @tparam ValueType
 * @tparam KeyComparator
 * @param page
 * @param bpm
 * @param out
 */
INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::ToGraph(BPlusTreePage *page, BufferPoolManager *bpm, std::ofstream &out) const {
  std::string leaf_prefix("LEAF_");
  std::string internal_prefix("INT_");
  if (page->IsLeafPage()) {
    auto *leaf = reinterpret_cast<LeafPage *>(page);
    // Print node name
    out << leaf_prefix << leaf->GetPageId();
    // Print node properties
    out << "[shape=plain color=green ";
    // Print data of the node
    out << "label=<<TABLE BORDER=\"0\" CELLBORDER=\"1\" CELLSPACING=\"0\" CELLPADDING=\"4\">\n";
    // Print data
    out << "<TR><TD COLSPAN=\"" << leaf->GetSize() << "\">P=" << leaf->GetPageId() << "</TD></TR>\n";
    out << "<TR><TD COLSPAN=\"" << leaf->GetSize() << "\">"
        << "max_size=" << leaf->GetMaxSize() << ",min_size=" << leaf->GetMinSize() << ",size=" << leaf->GetSize()
        << "</TD></TR>\n";
    out << "<TR>";
    for (int i = 0; i < leaf->GetSize(); i++) {
      out << "<TD>" << leaf->KeyAt(i) << "</TD>\n";
    }
    out << "</TR>";
    // Print table end
    out << "</TABLE>>];\n";
    // Print Leaf node link if there is a next page
    if (leaf->GetNextPageId() != INVALID_PAGE_ID) {
      out << leaf_prefix << leaf->GetPageId() << " -> " << leaf_prefix << leaf->GetNextPageId() << ";\n";
      out << "{rank=same " << leaf_prefix << leaf->GetPageId() << " " << leaf_prefix << leaf->GetNextPageId() << "};\n";
    }

    // Print parent links if there is a parent
    if (leaf->GetParentPageId() != INVALID_PAGE_ID) {
      out << internal_prefix << leaf->GetParentPageId() << ":p" << leaf->GetPageId() << " -> " << leaf_prefix
          << leaf->GetPageId() << ";\n";
    }
  } else {
    auto *inner = reinterpret_cast<InternalPage *>(page);
    // Print node name
    out << internal_prefix << inner->GetPageId();
    // Print node properties
    out << "[shape=plain color=pink ";  // why not?
    // Print data of the node
    out << "label=<<TABLE BORDER=\"0\" CELLBORDER=\"1\" CELLSPACING=\"0\" CELLPADDING=\"4\">\n";
    // Print data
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
    // Print table end
    out << "</TABLE>>];\n";
    // Print Parent link
    if (inner->GetParentPageId() != INVALID_PAGE_ID) {
      out << internal_prefix << inner->GetParentPageId() << ":p" << inner->GetPageId() << " -> " << internal_prefix
          << inner->GetPageId() << ";\n";
    }
    // Print leaves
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

/**
 * This function is for debug only, you don't need to modify
 * @tparam KeyType
 * @tparam ValueType
 * @tparam KeyComparator
 * @param page
 * @param bpm
 */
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
    std::cout << "Internal Page: " << internal->GetPageId() << " parent: " << internal->GetParentPageId() << std::endl;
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
