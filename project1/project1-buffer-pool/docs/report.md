# Project #1 代码审查报告：缓冲池管理器

本文记录 Project #1 的实现、逐条缺陷分析，以及验收方法与结果。

- 组件：可扩展哈希表、LRU-K 置换器、缓冲池管理器
- 代码：`project1-buffer-pool/src/`（覆盖到课程 `bustub_initial/src/` 即可编译）
- 补丁：`docs/changes.patch`（相对课程骨架的 unified diff，4 个文件 / 893 行）
- 日志：`docs/verification-log.txt`

---

## 1. 验收方法

课程自带的三个测试文件共 29 个用例，全部启用（本仓库的测试没有 `DISABLED_` 前缀）。但它们对以下行为**没有断言**，因此单靠官方测试不足以说明实现正确：

| 未被覆盖的行为 | 后果 |
| --- | --- |
| `FlushAllPages()` 从未被调用 | 持锁后回调自身导致的自死锁无法被发现 |
| `FlushPage()` 之后 `IsDirty()` 的状态 | 脏位不清，页会被反复写回 |
| 对**已存在的键**做 `Insert` | 先分裂后查重 → 满桶纯更新也会分裂，桶数与局部深度全错 |
| 桶满时的分裂搬运 | 用 `Bucket::Insert` 搬元素并忽略返回值 → 静默丢键 |

因此补充了 `tests/extra_test.cpp`（9 个用例）专门打这些点，并做了"原始骨架 vs 修复实现"的对照运行。

环境：Ubuntu 22.04.5 LTS、g++ 11.4.0、clang 14.0.0、cmake 3.22.1，`Debug` 构建（ASAN 开启）。

---

## 2. 逐条缺陷与修复

### A. 缓冲池管理器

#### A1 `FlushAllPgsImp()` 自死锁 + 不跳过无效页

```cpp
// 原实现
void BufferPoolManagerInstance::FlushAllPgsImp() {
  std::scoped_lock<std::mutex> lock(latch_);                    // 持锁
  for (frame_id_t frame_id = 0; frame_id < pool_size_; frame_id++) {
    FlushPgImp(pages_[frame_id].GetPageId());                    // 又去锁同一把 std::mutex
  }
}
```

`std::mutex` 不可重入，同线程二次加锁是 UB（实测永久阻塞）。此外循环还会对空闲帧（`page_id_ == INVALID_PAGE_ID`）发起 `page_table_->Find`。

修复：持锁后直接写盘，不回调 public 接口，并跳过空闲帧。

```cpp
void BufferPoolManagerInstance::FlushAllPgsImp() {
  std::scoped_lock<std::mutex> lock(latch_);
  // 不能调用 FlushPgImp()：本函数已持有 latch_，而 std::mutex 不可重入
  for (size_t i = 0; i < pool_size_; i++) {
    Page &frame = pages_[i];
    if (frame.page_id_ == INVALID_PAGE_ID) { continue; }
    disk_manager_->WritePage(frame.page_id_, frame.GetData());
    frame.is_dirty_ = false;
  }
}
```

#### A2 `FlushPgImp()` 写盘后不清脏位

原实现 `disk_manager_->WritePage(page_id, pages_[frame_id].data_)` 之后直接 `return true`，从不把 `is_dirty_` 置回 `false`。骨架注释明确要求 "reset the dirty flag after flushing the page"。后果：flush 过的页仍是脏的，下次淘汰会再写一遍；`IsDirty()` 永远返回 true。

修复：用 `frame.GetData()`，写盘后清脏位，并拒绝 `INVALID_PAGE_ID`。

```cpp
auto BufferPoolManagerInstance::FlushPgImp(page_id_t page_id) -> bool {
  if (page_id == INVALID_PAGE_ID) { return false; }
  std::scoped_lock<std::mutex> lock(latch_);
  frame_id_t frame_id;
  if (!page_table_->Find(page_id, frame_id)) { return false; }
  Page &frame = pages_[frame_id];
  disk_manager_->WritePage(page_id, frame.GetData());
  frame.is_dirty_ = false;
  return true;
}
```

#### A3 `NewPgImp()` 先分配 page id、后抢帧

原实现先 `*page_id = AllocatePage();`（即 `next_page_id_++`），再去找可用帧，找不到就 `return nullptr` —— page id 已经被消耗，编号永久跳空。另外 `next_page_id_` 是 `std::atomic`，`fetch_add(1)` 比 `++` 语义更明确。

修复：先 `GetAvailableFrame()`，成功后才 `AllocatePage()`；`AllocatePage()` 改为 `return next_page_id_.fetch_add(1);`。

#### A4 取帧逻辑重复

`NewPgImp` 与 `FetchPgImp` 各写了一遍"空闲链表 → 淘汰 → 脏页写回"。抽成私有 helper（头文件只加一行声明）：

```cpp
auto BufferPoolManagerInstance::GetAvailableFrame(frame_id_t *frame_id) -> bool {
  if (!free_list_.empty()) {
    *frame_id = free_list_.front(); free_list_.pop_front(); return true;
  }
  if (!replacer_->Evict(frame_id)) { return false; }
  Page &victim = pages_[*frame_id];
  if (victim.page_id_ != INVALID_PAGE_ID && victim.is_dirty_) {
    disk_manager_->WritePage(victim.page_id_, victim.GetData());
    victim.is_dirty_ = false;
  }
  return true;
}
```

> 说明：原实现在淘汰时**是有写回的**（`NewPgImp` 与 `FetchPgImp` 里都有 `if (IsDirty()) WritePage(...)`），这一条属于重构而非修 bug。

### B. 可扩展哈希表

#### B1 `Insert()` 先分裂、后查重

原实现先 `while (dir_[IndexOf(key)]->IsFull()) { 分裂 }`，循环结束后才去找同 key 改值。对满桶里已存在的键做更新会先分裂一次。

修复：查重前置。

```cpp
void ExtendibleHashTable<K, V>::Insert(const K &key, const V &value) {
  std::scoped_lock<std::mutex> lock(latch_);
  for (auto &item : dir_[IndexOf(key)]->GetItems()) {
    if (item.first == key) { item.second = value; return; }
  }
  while (dir_[IndexOf(key)]->IsFull()) { RedistributeBucket(dir_[IndexOf(key)]); }
  dir_[IndexOf(key)]->Insert(key, value);
}
```

#### B2 `IndexOf()` 用 `int` 做掩码

```cpp
int mask = (1 << global_depth_) - 1;      // 深度 31 时 1<<31 是有符号溢出（UB）
```

修复：`const size_t mask = (1ULL << global_depth_) - 1;`，返回类型 `size_t`。

#### B3 用了 `std::any_of` / `std::find_if` 却没有 `#include <algorithm>`

原文件只 include 了 `<memory> <mutex> <utility>`，在 libstdc++ 上靠传递包含侥幸编过，换编译器直接失败（MSVC 下 `C2039`）。修复：补 `#include <algorithm>`。

#### B4 分裂时用 `Bucket::Insert` 搬元素并忽略返回值

```cpp
// 原实现
for (auto &item : bucket->GetItems()) {
  if (std::hash<K>()(item.first) & mask) { bucket_1->Insert(item.first, item.second); }
  else { bucket_0->Insert(item.first, item.second); }
}
```

`Insert` 返回 `false`（桶满）时什么也不做——键被静默丢弃。虽然按定义不会发生，但这是没有保护的隐性假设。

修复：`std::list::splice` 直接搬节点，不可能失败。

```cpp
for (auto it = old_items.begin(); it != old_items.end();) {
  if ((std::hash<K>()(it->first) & mask) != 0U) { new_items.splice(new_items.end(), old_items, it++); }
  else { ++it; }
}
```

#### B5 `Bucket::Insert` 无"存在则改值"，`Bucket::Find` 依赖 `any_of` 的副作用

原 `Bucket::Insert` 只判断 `IsFull()` 然后 `emplace_back`，同一桶内重复插入同一 key 会留下两条记录。原 `Bucket::Find` 用 `std::any_of` 在 lambda 里改引用参数再 `return true`。

修复：`Insert` 先线性查重（命中则改值），`Find` 改朴素循环，`Remove` 保持 `find_if` + `erase`。

### C. LRU-K 置换器

淘汰语义本身是正确的：`history_list_` 存访问次数 < k 的帧（k-distance = +∞，按第一次访问时间排队），`cache_list_` 存访问次数 ≥ k 的帧（按最近一次访问时间排队）；`Evict` 先扫 history，扫不到可驱逐项再扫 cache。官方 `Evict` 用例可以验证这一点：k=3、访问序列 `1,2,3,4,1,2,3,1,2`，第一个被淘汰的必须是 3（首次访问 ts2 早于 4 的 ts3），而不是刚被访问过的老帧。因此这一组只修边界与健壮性。

#### C6 边界检查 off-by-one，且不判负数

```cpp
if (frame_id > static_cast<int>(replacer_size_)) { throw std::exception(); }
```

- 少了等号：`frame_id == replacer_size_` 越界却能通过；
- 负数完全不拦：`frame_id = -1` 通过后，后续 `access_count_[-1]` 是 UB；
- `throw std::exception()` 不携带任何信息。

修复：

```cpp
if (frame_id < 0 || static_cast<size_t>(frame_id) >= replacer_size_) {
  throw std::out_of_range("LRUKReplacer::Remove: invalid frame id");
}
```

#### C7 `curr_size_` 在 `size_t` 上 `+= -1` 会回绕；`operator[]` 查询即插入

```cpp
if (set_evictable != is_evictable_[frame_id]) { curr_size_ += (set_evictable ? 1 : -1); }
```

`? 1 : -1` 被统一提升为 `size_t`，所谓"减一"实际加的是 `SIZE_MAX`。

更隐蔽的一处：`Remove()` 里 `history_list_.erase(history_map_[frame_id])`。`std::unordered_map::operator[]` 在键不存在时会插入默认构造的值——`std::list::iterator` 的默认值是 `end()`，随后 `erase(end())` 是 UB。

修复：计数器用显式分支；所有只读查询改 `find()`；`Remove()` 里先 `find` 再 `erase`。

```cpp
if (set_evictable) { curr_size_++; }
else if (curr_size_ > 0) { curr_size_--; }        // size_t 不能直接自减

auto hist = history_map_.find(frame_id);
if (hist != history_map_.end()) { history_list_.erase(hist->second); history_map_.erase(hist); }
```

---

## 3. 结果

| 测试 | 原始骨架 | 本实现 |
| --- | --- | --- |
| `extendible_hash_table_test`（12） | 12 passed | 12 passed |
| `lru_k_replacer_test`（4） | 4 passed | 4 passed |
| `buffer_pool_manager_instance_test`（13） | 13 passed | 13 passed |
| `extra_test`（9，补充） | 6 passed / **3 failed** | **9 passed** |
| clang-format / cpplint / clang-tidy | — | 6 文件干净 / 0 error / 0 warning |

原始骨架在补充测试上的失败信息：

```
[ RUN      ] ExtraTest.FlushAllPagesDoesNotDeadlock
extra_test.cpp:38: Failure
Value of: finished      Actual: false      Expected: true
FlushAllPages() did not return within 3s -> self-deadlock
[  FAILED  ] ExtraTest.FlushAllPagesDoesNotDeadlock (3069 ms)

extra_test.cpp:63: Failure        // FlushPageClearsDirtyFlag: IsDirty() 仍为 true
extra_test.cpp:145: Failure       // UpdateExistingKeyDoesNotSplit: GetNumBuckets() 1 → 2
```

---

## 4. 关于平台差异

MSVC 的 `std::hash<int>` 不是恒等函数（例如 `hash(1) = 12478008331234465636`），而官方哈希测试中 `InsertSplit`、`InsertMultipleSplit`、`LocalDepth`、`Remove` 四个用例的期望值（如 `{2,2,2,2}`、`{3,1,2,1,3,1,2,1}`）是按 libstdc++ 的恒等哈希写死的。因此这些用例在 Windows/MSVC 下必然失败，与实现无关；本项目的验证全部在 Linux + libstdc++ 下完成。另有 `rand_r`、`__attribute__((__unused__))` 等 POSIX 扩展，MSVC 需要额外兼容层。