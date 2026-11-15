//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// extendible_hash_table.cpp
//
// Identification: src/container/hash/extendible_hash_table.cpp
//
// Copyright (c) 2022, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <cassert>
#include <cstdlib>
#include <functional>
#include <list>
#include <string>
#include <utility>

#include "container/hash/extendible_hash_table.h"
#include "storage/page/page.h"

namespace bustub {

template <typename K, typename V>
ExtendibleHashTable<K, V>::ExtendibleHashTable(size_t bucket_size) : bucket_size_(bucket_size) {
  // 目录初始只有一项，指向一个局部深度为 0、全局深度也为 0 的空桶
  dir_.push_back(std::make_shared<Bucket>(bucket_size, 0));
}

template <typename K, typename V>
auto ExtendibleHashTable<K, V>::IndexOf(const K &key) -> size_t {
  // 取哈希值的低 global_depth_ 位作为目录下标
  const size_t mask = (1ULL << global_depth_) - 1;
  return std::hash<K>()(key) & mask;
}

template <typename K, typename V>
auto ExtendibleHashTable<K, V>::GetGlobalDepth() const -> int {
  std::scoped_lock<std::mutex> lock(latch_);
  return GetGlobalDepthInternal();
}

template <typename K, typename V>
auto ExtendibleHashTable<K, V>::GetGlobalDepthInternal() const -> int {
  return global_depth_;
}

template <typename K, typename V>
auto ExtendibleHashTable<K, V>::GetLocalDepth(int dir_index) const -> int {
  std::scoped_lock<std::mutex> lock(latch_);
  return GetLocalDepthInternal(dir_index);
}

template <typename K, typename V>
auto ExtendibleHashTable<K, V>::GetLocalDepthInternal(int dir_index) const -> int {
  return dir_[static_cast<size_t>(dir_index)]->GetDepth();
}

template <typename K, typename V>
auto ExtendibleHashTable<K, V>::GetNumBuckets() const -> int {
  std::scoped_lock<std::mutex> lock(latch_);
  return GetNumBucketsInternal();
}

template <typename K, typename V>
auto ExtendibleHashTable<K, V>::GetNumBucketsInternal() const -> int {
  return num_buckets_;
}

template <typename K, typename V>
auto ExtendibleHashTable<K, V>::Find(const K &key, V &value) -> bool {
  std::scoped_lock<std::mutex> lock(latch_);
  return dir_[IndexOf(key)]->Find(key, value);
}

template <typename K, typename V>
auto ExtendibleHashTable<K, V>::Remove(const K &key) -> bool {
  std::scoped_lock<std::mutex> lock(latch_);
  return dir_[IndexOf(key)]->Remove(key);
}

template <typename K, typename V>
void ExtendibleHashTable<K, V>::Insert(const K &key, const V &value) {
  std::scoped_lock<std::mutex> lock(latch_);

  // 1. 键已存在时只更新值。这一步必须放在分裂之前：否则对一个满桶做纯更新
  //    也会白白分裂，GetNumBuckets / GetLocalDepth 的结果全都会错。
  auto target_bucket = dir_[IndexOf(key)];
  for (auto &item : target_bucket->GetItems()) {
    if (item.first == key) {
      item.second = value;
      return;
    }
  }

  // 2. 桶满了才分裂，直到这个键所在的桶出现空位
  while (dir_[IndexOf(key)]->IsFull()) {
    RedistributeBucket(dir_[IndexOf(key)]);
  }

  // 3. 此时必定有空位
  dir_[IndexOf(key)]->Insert(key, value);
}

template <typename K, typename V>
auto ExtendibleHashTable<K, V>::RedistributeBucket(std::shared_ptr<Bucket> bucket) -> void {
  // 1. 局部深度 == 全局深度时，全局深度 +1 并把目录翻倍
  if (bucket->GetDepth() == global_depth_) {
    const size_t capacity = dir_.size();
    global_depth_++;
    dir_.resize(capacity * 2);
    for (size_t i = 0; i < capacity; i++) {
      dir_[i + capacity] = dir_[i];
    }
  }

  // 2. 新建一个兄弟桶，把新增那一位为 1 的键搬过去。
  //    用 splice 直接搬链表节点，不走 Bucket::Insert，避免桶满时丢键。
  const size_t mask = 1ULL << bucket->GetDepth();
  auto new_bucket = std::make_shared<Bucket>(bucket_size_, bucket->GetDepth() + 1);
  auto &old_items = bucket->GetItems();
  auto &new_items = new_bucket->GetItems();
  for (auto it = old_items.begin(); it != old_items.end();) {
    if ((std::hash<K>()(it->first) & mask) != 0U) {
      new_items.splice(new_items.end(), old_items, it++);
    } else {
      ++it;
    }
  }
  bucket->IncrementDepth();
  num_buckets_++;

  // 3. 把原本指向旧桶的目录项按新增那一位掰成两半
  for (size_t i = 0; i < dir_.size(); i++) {
    if (dir_[i] == bucket) {
      dir_[i] = ((i & mask) != 0U) ? new_bucket : bucket;
    }
  }
}

//===--------------------------------------------------------------------===//
// Bucket
//===--------------------------------------------------------------------===//

template <typename K, typename V>
ExtendibleHashTable<K, V>::Bucket::Bucket(size_t array_size, int depth) : size_(array_size), depth_(depth) {}

template <typename K, typename V>
auto ExtendibleHashTable<K, V>::Bucket::Find(const K &key, V &value) -> bool {
  for (const auto &item : list_) {
    if (item.first == key) {
      value = item.second;
      return true;
    }
  }
  return false;
}

template <typename K, typename V>
auto ExtendibleHashTable<K, V>::Bucket::Remove(const K &key) -> bool {
  for (auto it = list_.begin(); it != list_.end(); ++it) {
    if (it->first == key) {
      list_.erase(it);
      return true;
    }
  }
  return false;
}

template <typename K, typename V>
auto ExtendibleHashTable<K, V>::Bucket::Insert(const K &key, const V &value) -> bool {
  // 1. 键已存在则只更新值
  for (auto &item : list_) {
    if (item.first == key) {
      item.second = value;
      return true;
    }
  }
  // 2. 桶满则插入失败
  if (IsFull()) {
    return false;
  }
  // 3. 正常插入
  list_.emplace_back(key, value);
  return true;
}

template class ExtendibleHashTable<page_id_t, Page *>;
template class ExtendibleHashTable<Page *, std::list<Page *>::iterator>;
template class ExtendibleHashTable<int, int>;

template class ExtendibleHashTable<int, std::string>;
template class ExtendibleHashTable<int, std::list<int>::iterator>;

}  // namespace bustub
