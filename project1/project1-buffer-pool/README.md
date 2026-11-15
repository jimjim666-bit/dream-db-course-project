# Project #1 — 缓冲池管理器（Buffer Pool Manager）

CMU 15-445 / 数据库系统原理课程 Project #1。实现三个相互依赖的组件：

1. **可扩展哈希表**（`container/hash/extendible_hash_table.cpp`）—— 页表 `page_id → frame_id` 的底层结构；
2. **LRU-K 置换器**（`buffer/lru_k_replacer.cpp`）—— 决定淘汰哪个帧；
3. **缓冲池管理器**（`buffer/buffer_pool_manager_instance.cpp`）—— 把前两者和磁盘管理器串起来。

---

## 1. 目录

```
project1-buffer-pool/
├── src/                                      ← 覆盖到 bustub_initial/src/ 即可编译
│   ├── buffer/buffer_pool_manager_instance.cpp
│   ├── buffer/lru_k_replacer.cpp
│   ├── container/hash/extendible_hash_table.cpp
│   └── include/
│       ├── buffer/buffer_pool_manager_instance.h
│       ├── buffer/lru_k_replacer.h
│       └── container/hash/extendible_hash_table.h
├── tests/extra_test.cpp                      ← 自己补充的 9 个测试
└── docs/
    ├── report.md                             ← 逐条缺陷分析与修复说明
    ├── changes.patch                         ← 相对课程骨架的 unified diff
    └── verification-log.txt                  ← 全量验证日志
```

只提交需要改动的 6 个文件，其余文件（`storage/`、`common/`、测试、CMake 等）来自课程提供的 `bustub_initial`。

---

## 2. 实现要点

### 2.1 可扩展哈希表

- **目录**：`std::vector<std::shared_ptr<Bucket>>`，全局深度 `global_depth_`，目录项数恒等于 `2^global_depth_`。取下标用位掩码：

  ```cpp
  auto ExtendibleHashTable<K, V>::IndexOf(const K &key) -> size_t {
    const size_t mask = (1ULL << global_depth_) - 1;   // 用 size_t 而非 int，深度 ≥31 也不会溢出
    return std::hash<K>()(key) & mask;
  }
  ```

- **插入顺序**：查重 → 分裂 → 写入。查重必须放在分裂之前，否则"对满桶里已有的键做更新"也会触发一次分裂。

  ```cpp
  void ExtendibleHashTable<K, V>::Insert(const K &key, const V &value) {
    std::scoped_lock<std::mutex> lock(latch_);
    for (auto &item : dir_[IndexOf(key)]->GetItems()) {
      if (item.first == key) { item.second = value; return; }   // 已存在：只更新
    }
    while (dir_[IndexOf(key)]->IsFull()) { RedistributeBucket(dir_[IndexOf(key)]); }
    dir_[IndexOf(key)]->Insert(key, value);
  }
  ```

- **分裂**：局部深度等于全局深度时目录翻倍（复制的目录项共享同一个桶）；然后把"新增那一位为 1"的键搬到新桶。搬迁用 `list::splice` 直接搬节点，不经过 `Bucket::Insert`，因此不会因为桶满而丢键：

  ```cpp
  const size_t mask = 1ULL << bucket->GetDepth();
  auto new_bucket = std::make_shared<Bucket>(bucket_size_, bucket->GetDepth() + 1);
  for (auto it = old_items.begin(); it != old_items.end();) {
    if ((std::hash<K>()(it->first) & mask) != 0U) { new_items.splice(new_items.end(), old_items, it++); }
    else { ++it; }
  }
  bucket->IncrementDepth();
  num_buckets_++;
  for (size_t i = 0; i < dir_.size(); i++) {
    if (dir_[i] == bucket) { dir_[i] = ((i & mask) != 0U) ? new_bucket : bucket; }
  }
  ```

- **桶**：`std::list<pair<K,V>>` + `Find` / `Insert` / `Remove`。`Insert` 先找同 key（命中则改值），桶满再返回 `false`；`Find` 用朴素循环，不依赖 `std::any_of` 的副作用。

### 2.2 LRU-K 置换器

两个链表表达"backward k-distance 是 +inf 还是有限值"：

| 容器 | 含义 | 淘汰顺序 |
| --- | --- | --- |
| `history_list_` | 访问次数 < k，k-distance = +∞ | 按**第一次**访问时间，尾部最旧 |
| `cache_list_` | 访问次数 ≥ k，k-distance 有限 | 按**最近一次**访问时间，尾部最久未用 |

`Evict` 先扫 `history_list_`，全都没有可驱逐项时才扫 `cache_list_`：

```cpp
for (auto it = history_list_.rbegin(); it != history_list_.rend(); ++it) {
  auto ev = is_evictable_.find(*it);
  if (ev != is_evictable_.end() && ev->second) {
    victim = *it;
    hist_it = std::next(it).base();   // 反向迭代器转正向
    break;
  }
}
```

`RecordAccess` 的三条分支：

- 次数 < k：**只在第一次访问时**入 `history`（不重复入队、也不挪表头——history 里的帧 k-distance 全是 +∞，先后只由第一次访问决定，挪表头会把淘汰顺序搞反）；
- 次数 == k：从 `history` 摘出，进 `cache` 表头；
- 次数 > k：从 `cache` 原来的位置摘下，重新插到表头（表示"最近访问过"）。

计数器与边界：

```cpp
if (frame_id < 0 || static_cast<size_t>(frame_id) >= replacer_size_) {
  throw std::out_of_range("LRUKReplacer::SetEvictable: invalid frame id");
}
...
if (set_evictable) { curr_size_++; }
else if (curr_size_ > 0) { curr_size_--; }     // size_t 不能直接 --，先确认非 0
```

所有只读查询一律 `find()`，不用 `operator[]`（后者查到不存在的 key 时会插入默认值，`history_map_` 的默认值恰好是 `end()` 迭代器，再 `erase(end())` 就是 UB）。

### 2.3 缓冲池管理器

取帧逻辑抽成一个私有方法，供 `NewPgImp` 与 `FetchPgImp` 共用：

```cpp
auto BufferPoolManagerInstance::GetAvailableFrame(frame_id_t *frame_id) -> bool {
  if (!free_list_.empty()) { *frame_id = free_list_.front(); free_list_.pop_front(); return true; }
  if (!replacer_->Evict(frame_id)) { return false; }          // 全被 pin 住 → 上层返回 nullptr
  Page &victim = pages_[*frame_id];
  if (victim.page_id_ != INVALID_PAGE_ID && victim.is_dirty_) { // 淘汰脏页必须先写回
    disk_manager_->WritePage(victim.page_id_, victim.GetData());
    victim.is_dirty_ = false;
  }
  return true;
}
```

各接口的要点：

| 接口 | 要点 |
| --- | --- |
| `NewPgImp` | **先抢帧，抢到了才 `AllocatePage()`**，否则分配失败会白烧一个 page id；旧页要从 `page_table_` 摘掉再复用帧 |
| `FetchPgImp` | 命中则 `pin_count_++` + `RecordAccess` + `SetEvictable(false)`；未命中则取帧、必要时写回、`ReadPage` 进来 |
| `UnpinPgImp` | `is_dirty` 为 true 才置脏位（只置不清）；`pin_count_` 归零才让帧可驱逐 |
| `FlushPgImp` | 写盘后**清脏位**，用 `GetData()` 而不是裸 `data_`，拒绝 `INVALID_PAGE_ID` |
| `FlushAllPgsImp` | 持锁后**直接写盘**，不回调 `FlushPgImp`（`latch_` 是不可重入的 `std::mutex`，回调就是自死锁）；跳过空闲帧 |
| `DeletePgImp` | `replacer_->Remove` → `ResetMemory` → `page_table_->Remove` → 回 `free_list_` → `DeallocatePage` |

全类共用一把 `std::mutex latch_`，所有 public 接口在入口 `std::scoped_lock`。

---

## 3. 验证

### 3.1 环境

| 项目 | 值 |
| --- | --- |
| 系统 | Ubuntu 22.04.5 LTS（WSL2） |
| 编译器 | g++ 11.4.0 / clang 14.0.0 |
| 构建 | cmake 3.22.1，`-DCMAKE_BUILD_TYPE=Debug`（默认开 ASAN） |
| 检查工具 | clang-format 14、clang-tidy 14、课程自带 `cpplint.py` |

### 3.2 命令

```bash
mkdir -p build && cd build && cmake -DCMAKE_BUILD_TYPE=Debug .. && make -j"$(nproc)"
./test/extendible_hash_table_test
./test/lru_k_replacer_test
./test/buffer_pool_manager_instance_test
```

补充测试（`tests/extra_test.cpp`）按其他 P1 测试的方式加进 `test/CMakeLists.txt`，或直接：

```bash
g++ -std=c++17 -fsanitize=address -I src/include -I third_party/googletest/googletest/include \
    -I third_party/fmt/include -c extra_test.cpp -o /tmp/extra_test.o
g++ -fsanitize=address -o /tmp/extra_test /tmp/extra_test.o build/lib/libbustub.a \
    build/lib/libgtest.a build/lib/libgmock_main.a build/lib/libgmock.a build/lib/libfmtd.a \
    build/lib/libfort.a build/lib/libbustub_murmur3.a build/lib/libduckdb_pg_query.a -lpthread
/tmp/extra_test
```

### 3.3 结果

| 测试 | 结果 |
| --- | --- |
| `extendible_hash_table_test` | 12 / 12 passed |
| `lru_k_replacer_test` | 4 / 4 passed |
| `buffer_pool_manager_instance_test` | 13 / 13 passed |
| `extra_test`（补充） | 9 / 9 passed |
| `clang-format --dry-run --Werror` | 6 个文件全部干净 |
| `cpplint --linelength=120` | 0 error |
| `clang-tidy -p build` | 0 warning |

作为对照，课程原始骨架里的实现也能通过全部 29 个官方用例，但在我补的 9 个测试上会挂 3 个：

```
[  FAILED  ] ExtraTest.FlushAllPagesDoesNotDeadlock      (3069 ms，3 秒超时判定自死锁)
[  FAILED  ] ExtraTest.FlushPageClearsDirtyFlag          (flush 后 IsDirty() 仍为 true)
[  FAILED  ] ExtraTest.UpdateExistingKeyDoesNotSplit      (满桶纯更新导致 GetNumBuckets() 1→2)
```

原因是官方测试**从未调用 `FlushAllPages()`**、没有"flush 后必须不脏"的断言，也从不更新已存在的键。
详见 [docs/report.md](docs/report.md) 与 [docs/verification-log.txt](docs/verification-log.txt)。

---

## 4. 补充测试覆盖点

| 用例 | 打的是什么 |
| --- | --- |
| `FlushAllPagesDoesNotDeadlock` | 另起线程调 `FlushAllPages()`，3 秒不返回即判失败（自死锁）|
| `FlushPageClearsDirtyFlag` | 写盘后 `IsDirty()` 必须为 false |
| `EvictionWritesBackDirtyPage` | 脏页被换出后重新读取，内容必须是新的 |
| `NullWhenPoolExhausted` | 所有帧都被 pin 住时 `NewPage` 返回 `nullptr` |
| `DeletePageSemantics` | 删除后帧回收、页表清理、重新 Fetch 的行为 |
| `UpdateExistingKeyDoesNotSplit` | 满桶更新已有键，桶数必须不变 |
| `StressInsertFindRemove` | 3000 个键的增删查一致性 |
| `LRUKPrefersUnderK` | k-distance 为 +∞ 的帧之间按第一次访问时间淘汰 |
| `RemoveAndSizeEdgeCases` | `Size()` 计数、非法帧号、重复 `Remove` |

---

## 5. 说明

- **Windows/MSVC 上不要直接判分**：MSVC 的 `std::hash<int>` 不是恒等函数，而官方哈希测试有 4 个断言（`InsertSplit`、`InsertMultipleSplit`、`LocalDepth`、`Remove`）的期望值是按 libstdc++ 的恒等哈希写死的，在 MSVC 下会"莫名失败"；另外 `rand_r`、`__attribute__` 也需要额外兼容层。课程推荐用 Linux 环境。
- 代码按课程 `.clang-format`（Google 风格、列宽 120、`PointerAlignment: Right`）格式化，6 个文件统一 LF 换行、UTF-8 无 BOM。