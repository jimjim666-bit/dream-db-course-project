//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// buffer_pool_manager_instance.cpp
//
// Identification: src/buffer/buffer_pool_manager.cpp
//
// Copyright (c) 2015-2021, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "buffer/buffer_pool_manager_instance.h"

#include "common/macros.h"
#include "storage/page/page.h"

namespace bustub {

BufferPoolManagerInstance::BufferPoolManagerInstance(size_t pool_size, DiskManager *disk_manager, size_t replacer_k,
                                                     LogManager *log_manager)
    : pool_size_(pool_size), disk_manager_(disk_manager), log_manager_(log_manager) {
  // we allocate a consecutive memory space for the buffer pool
  pages_ = new Page[pool_size_];
  page_table_ = new ExtendibleHashTable<page_id_t, frame_id_t>(bucket_size_);
  replacer_ = new LRUKReplacer(pool_size, replacer_k);

  // Initially, every page is in the free list.
  for (size_t i = 0; i < pool_size_; ++i) {
    free_list_.emplace_back(static_cast<int>(i));
  }
}

BufferPoolManagerInstance::~BufferPoolManagerInstance() {
  delete[] pages_;
  delete page_table_;
  delete replacer_;
}

auto BufferPoolManagerInstance::AllocatePage() -> page_id_t { return next_page_id_.fetch_add(1); }

auto BufferPoolManagerInstance::GetAvailableFrame(frame_id_t *frame_id) -> bool {
  // 先从空闲链表拿，再让 replacer 挑一个可驱逐的受害者
  if (!free_list_.empty()) {
    *frame_id = free_list_.front();
    free_list_.pop_front();
    return true;
  }
  if (!replacer_->Evict(frame_id)) {
    return false;
  }
  // 被淘汰的帧如果还脏，必须先把它的内容写回磁盘，否则数据就丢了
  Page &victim = pages_[*frame_id];
  if (victim.page_id_ != INVALID_PAGE_ID && victim.is_dirty_) {
    disk_manager_->WritePage(victim.page_id_, victim.GetData());
    victim.is_dirty_ = false;
  }
  return true;
}

auto BufferPoolManagerInstance::NewPgImp(page_id_t *page_id) -> Page * {
  std::scoped_lock<std::mutex> lock(latch_);

  // 先抢帧，抢不到就直接返回 nullptr。
  // 原实现先 AllocatePage() 再抢帧，抢不到时白白烧掉一个 page id。
  frame_id_t frame_id;
  if (!GetAvailableFrame(&frame_id)) {
    return nullptr;
  }

  const page_id_t new_page_id = AllocatePage();
  Page &frame = pages_[frame_id];

  // 被淘汰的旧页要从页表里摘掉，否则页表里会留下指向这个帧的野条目
  if (frame.page_id_ != INVALID_PAGE_ID) {
    page_table_->Remove(frame.page_id_);
  }

  frame.ResetMemory();
  frame.page_id_ = new_page_id;
  frame.is_dirty_ = false;
  frame.pin_count_ = 1;

  page_table_->Insert(new_page_id, frame_id);

  // 记录访问历史，并把它 pin 住（不可驱逐）
  replacer_->RecordAccess(frame_id);
  replacer_->SetEvictable(frame_id, false);

  *page_id = new_page_id;
  return &frame;
}

auto BufferPoolManagerInstance::FetchPgImp(page_id_t page_id) -> Page * {
  std::scoped_lock<std::mutex> lock(latch_);

  // 1. 命中缓冲池
  frame_id_t frame_id;
  if (page_table_->Find(page_id, frame_id)) {
    Page &frame = pages_[frame_id];
    frame.pin_count_++;
    replacer_->RecordAccess(frame_id);
    replacer_->SetEvictable(frame_id, false);
    return &frame;
  }

  // 2. 未命中：需要一个可复用的帧
  if (!GetAvailableFrame(&frame_id)) {
    return nullptr;
  }

  Page &frame = pages_[frame_id];
  if (frame.page_id_ != INVALID_PAGE_ID) {
    page_table_->Remove(frame.page_id_);
  }

  frame.ResetMemory();
  frame.page_id_ = page_id;
  frame.is_dirty_ = false;
  frame.pin_count_ = 1;

  // 从磁盘读进来
  disk_manager_->ReadPage(page_id, frame.GetData());
  page_table_->Insert(page_id, frame_id);

  replacer_->RecordAccess(frame_id);
  replacer_->SetEvictable(frame_id, false);

  return &frame;
}

auto BufferPoolManagerInstance::UnpinPgImp(page_id_t page_id, bool is_dirty) -> bool {
  std::scoped_lock<std::mutex> lock(latch_);

  frame_id_t frame_id;
  if (!page_table_->Find(page_id, frame_id)) {
    return false;
  }

  Page &frame = pages_[frame_id];
  if (frame.pin_count_ <= 0) {
    return false;
  }

  // 只置位、不清位：一个页只要被弄脏过就一直脏，直到 flush
  if (is_dirty) {
    frame.is_dirty_ = true;
  }
  frame.pin_count_--;

  // 没人 pin 了，这个帧才可以被驱逐
  if (frame.pin_count_ == 0) {
    replacer_->SetEvictable(frame_id, true);
  }
  return true;
}

auto BufferPoolManagerInstance::FlushPgImp(page_id_t page_id) -> bool {
  if (page_id == INVALID_PAGE_ID) {
    return false;
  }

  std::scoped_lock<std::mutex> lock(latch_);

  frame_id_t frame_id;
  if (!page_table_->Find(page_id, frame_id)) {
    return false;
  }

  Page &frame = pages_[frame_id];
  // 不论脏不脏都要写，写完清脏位（原实现漏了这一步）
  disk_manager_->WritePage(page_id, frame.GetData());
  frame.is_dirty_ = false;
  return true;
}

void BufferPoolManagerInstance::FlushAllPgsImp() {
  std::scoped_lock<std::mutex> lock(latch_);

  // 注意：这里不能调用 FlushPgImp()，因为本函数已经持有 latch_，
  // 而 latch_ 是不可重入的 std::mutex，会导致自死锁。
  for (size_t i = 0; i < pool_size_; i++) {
    Page &frame = pages_[i];
    if (frame.page_id_ == INVALID_PAGE_ID) {
      continue;
    }
    disk_manager_->WritePage(frame.page_id_, frame.GetData());
    frame.is_dirty_ = false;
  }
}

auto BufferPoolManagerInstance::DeletePgImp(page_id_t page_id) -> bool {
  std::scoped_lock<std::mutex> lock(latch_);

  frame_id_t frame_id;
  if (!page_table_->Find(page_id, frame_id)) {
    return true;  // 页本来就不在池里，视作删除成功
  }

  Page &frame = pages_[frame_id];
  if (frame.pin_count_ > 0) {
    return false;  // 还被 pin 着，删不了
  }

  // 从 replacer 里摘掉（此时 pin_count_ 为 0，一定是 evictable）
  replacer_->Remove(frame_id);
  page_table_->Remove(page_id);

  frame.ResetMemory();
  frame.page_id_ = INVALID_PAGE_ID;
  frame.is_dirty_ = false;
  frame.pin_count_ = 0;

  free_list_.push_back(frame_id);
  DeallocatePage(page_id);
  return true;
}

}  // namespace bustub
