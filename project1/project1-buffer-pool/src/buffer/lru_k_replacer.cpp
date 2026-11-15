//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// lru_k_replacer.cpp
//
// Identification: src/buffer/lru_k_replacer.cpp
//
// Copyright (c) 2015-2022, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "buffer/lru_k_replacer.h"
#include <iterator>
#include <stdexcept>

namespace bustub {

LRUKReplacer::LRUKReplacer(size_t num_frames, size_t k) : replacer_size_(num_frames), k_(k) {}

auto LRUKReplacer::Evict(frame_id_t *frame_id) -> bool {
  std::scoped_lock<std::mutex> lock(latch_);

  if (curr_size_ == 0) {
    return false;
  }

  // 1. 优先淘汰 backward k-distance 为 +inf 的帧（访问次数 < k），
  //    它们都在 history_list_ 里；多个 +inf 时淘汰「最早一次访问」最早的，
  //    也就是 history_list_ 的尾部。
  frame_id_t victim = -1;
  auto hist_it = history_list_.end();
  for (auto it = history_list_.rbegin(); it != history_list_.rend(); ++it) {
    auto ev = is_evictable_.find(*it);
    if (ev != is_evictable_.end() && ev->second) {
      victim = *it;
      hist_it = std::next(it).base();  // 反向迭代器转正向迭代器
      break;
    }
  }

  if (victim == -1) {
    // 2. 没有 +inf 的候选，就在 cache_list_ 里淘汰 k-距离最大的，
    //    也就是最久没有访问过的（链表尾部）。
    auto cache_it = cache_list_.end();
    for (auto it = cache_list_.rbegin(); it != cache_list_.rend(); ++it) {
      auto ev = is_evictable_.find(*it);
      if (ev != is_evictable_.end() && ev->second) {
        victim = *it;
        cache_it = std::next(it).base();
        break;
      }
    }
    if (victim == -1) {
      return false;
    }
    cache_map_.erase(victim);
    cache_list_.erase(cache_it);
    *frame_id = victim;
  } else {
    history_map_.erase(victim);
    history_list_.erase(hist_it);
    *frame_id = victim;
  }

  access_count_.erase(victim);
  is_evictable_.erase(victim);
  curr_size_--;
  return true;
}

void LRUKReplacer::RecordAccess(frame_id_t frame_id) {
  std::scoped_lock<std::mutex> lock(latch_);

  // 越界检查：合法下标是 [0, replacer_size_)，原实现写成 > 造成 off-by-one
  if (frame_id < 0 || static_cast<size_t>(frame_id) >= replacer_size_) {
    throw std::out_of_range("LRUKReplacer::RecordAccess: invalid frame id");
  }

  current_timestamp_++;

  // 新帧默认不可驱逐，等 SetEvictable 来决定；用 find 而不是 operator[]，
  // 避免仅仅因为「查过一次」就在表里凭空插入条目
  if (access_count_.find(frame_id) == access_count_.end()) {
    access_count_[frame_id] = 0;
    is_evictable_[frame_id] = false;
  }
  access_count_[frame_id]++;
  const size_t cnt = access_count_[frame_id];

  if (cnt < k_) {
    // 距离仍是 +inf：只按「第一次访问」的先后排队，同一帧不重复入队。
    // 不能在每次访问时把它挪到表头——history 里的帧 k-距离全是 +inf，
    // 谁先谁后只看第一次访问时间；挪表头会把「刚被访问过的老帧」排到
    // 队尾，淘汰顺序整反（官方 Evict 测试查的就是这个）。
    if (history_map_.find(frame_id) == history_map_.end()) {
      history_list_.push_front(frame_id);
      history_map_[frame_id] = history_list_.begin();
    }
  } else {
    // 访问次数达到 k，进入「有有限 k-距离」的集合
    auto old = history_map_.find(frame_id);
    if (old != history_map_.end()) {
      history_list_.erase(old->second);
      history_map_.erase(old);
    }
    auto old_cache = cache_map_.find(frame_id);
    if (old_cache != cache_map_.end()) {
      cache_list_.erase(old_cache->second);
      cache_map_.erase(old_cache);
    }
    cache_list_.push_front(frame_id);
    cache_map_[frame_id] = cache_list_.begin();
  }
}

void LRUKReplacer::SetEvictable(frame_id_t frame_id, bool set_evictable) {
  std::scoped_lock<std::mutex> lock(latch_);

  if (frame_id < 0 || static_cast<size_t>(frame_id) >= replacer_size_) {
    throw std::out_of_range("LRUKReplacer::SetEvictable: invalid frame id");
  }

  // 该帧没有被 RecordAccess 记录过：什么也不做
  auto cnt = access_count_.find(frame_id);
  if (cnt == access_count_.end()) {
    return;
  }

  auto ev = is_evictable_.find(frame_id);
  const bool old = (ev != is_evictable_.end()) && ev->second;
  if (old == set_evictable) {
    return;  // 状态没变，size 不该动
  }

  is_evictable_[frame_id] = set_evictable;
  if (set_evictable) {
    curr_size_++;
  } else {
    // curr_size_ 是 size_t，先确认不是 0 再减，避免回绕成天文数字
    if (curr_size_ > 0) {
      curr_size_--;
    }
  }
}

void LRUKReplacer::Remove(frame_id_t frame_id) {
  std::scoped_lock<std::mutex> lock(latch_);

  if (frame_id < 0 || static_cast<size_t>(frame_id) >= replacer_size_) {
    throw std::out_of_range("LRUKReplacer::Remove: invalid frame id");
  }

  if (access_count_.find(frame_id) == access_count_.end()) {
    return;  // 没有这个帧，直接返回
  }

  auto ev = is_evictable_.find(frame_id);
  if (ev == is_evictable_.end() || !ev->second) {
    throw std::runtime_error("LRUKReplacer::Remove: frame is not evictable");
  }

  auto hist = history_map_.find(frame_id);
  if (hist != history_map_.end()) {
    history_list_.erase(hist->second);
    history_map_.erase(hist);
  }
  auto cache = cache_map_.find(frame_id);
  if (cache != cache_map_.end()) {
    cache_list_.erase(cache->second);
    cache_map_.erase(cache);
  }

  access_count_.erase(frame_id);
  is_evictable_.erase(frame_id);
  curr_size_--;
}

auto LRUKReplacer::Size() -> size_t {
  std::scoped_lock<std::mutex> lock(latch_);
  return curr_size_;
}

}  // namespace bustub
