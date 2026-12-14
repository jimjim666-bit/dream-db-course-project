# Project 2 实现报告 — B+ Tree Index

## 1. 实验环境

- 系统：WSL2（Ubuntu 24.04），g++ 13.3.0，CMake 3.28，Make。
- 代码骨架：Bustub（CMU 15-445 Fall 2022 风格），缓冲池复用 Project 1 的 `BufferPoolManagerInstance`。
- 模板实例化：`GenericKey` 长度 4 / 8 / 16 / 32 / 64；叶子页 `ValueType = RID`，内部页 `ValueType = page_id_t`。

## 2. 任务对照与实现

### Task 1 — B+Tree Pages

**父页 `b_plus_tree_page.*`**：补齐页面类型、键值对数量 `size_`、最大数量 `max_size_`、父页 ID、自身页 ID 的 Getter/Setter；`GetMinSize()` 返回 `max_size / 2`（半满阈值）。

**内部页 `b_plus_tree_internal_page.*`**：条目为 `(KeyType, page_id_t)`，0 号槽的键无效、子指针有效。
- `Lookup(key)`：从最大槽位向 1 号槽回退，第一个 `key >= KeyAt(i)` 的槽位即为子指针槽，否则回 0。
- `InsertAt` / `RemoveAt`：槽位右移 / 左移并维护 `size_`。
- `MoveHalfTo`：右半部分迁移到新内部页，并把子节点父页 ID 改指向新节点。

**叶子页 `b_plus_tree_leaf_page.*`**：条目为 `(KeyType, RID)`，按键有序。
- `Lookup` 等值查找；`Insert` 有序插入且重复键返回 `false`；`RemoveAt` 前移删除；`MoveHalfTo` 迁移后半段并维护 `next_page_id_` 叶子链表。

### Task 2 — 插入 / 删除 / 单点查询（单线程）

`b_plus_tree.*`：

- `FindLeafPage`：从根下行，按内部页路由定位叶子，沿途持有的页面记录到 `held` 并写入事务 `page_set`。
- 插入 `Insert`：重复键返回 false；叶子写满时 `SplitLeaf` 分裂，再 `InsertIntoParent` 上提分隔键；父页满则递归分裂；根分裂时新建内部根。
- 删除 `Remove`：定位叶子删除；低于半满时 `CoalesceOrRedistribute`：可合并则 `Coalesce`，否则 `Redistribute` 向兄弟借键；内部根只剩一个子节点时塌缩。
- 点查 `GetValue`：下行定位叶子并返回 RID。
- 新节点一律走缓冲池 `NewPage`，未使用 `new/malloc` 分配大块内存。

### Task 3 — 索引迭代器 `index_iterator.*`

保存当前叶子页指针、槽位下标和缓冲池指针。实现 `IsEnd`、`operator*`、前置 `operator++`（越过页尾时沿 `next_page_id_` 翻页并 unpin 旧页）、`operator==/!=`；`Begin()` 到最左叶子，`Begin(key)` 按键定位，`End()` 返回空迭代器。迭代器只持有页面 pin，构造时下行获得的读锁在移交前释放，析构时 unpin。

### Task 4 — 并发索引（latch crabbing）

- 使用骨架提供的页面读写锁：搜索取读锁，插入 / 删除取写锁。
- 写路径采用保守的悲观 crabbing：下行时持有沿途写锁，整个修改与向上分裂 / 合并结束后由 `ReleaseAllLocks` 统一解锁并 unpin；持锁页同时登记在事务 `page_set`。搜索路径在拿到子页读锁后立即释放父页读锁。
- `root_page_id_` 由独立的 `std::mutex root_latch_` 保护，所有建根、换根、根塌缩都在该锁内更新，并调用 `UpdateRootPageId` 持久化到 header page。
- **换根竞态处理（关键）**：根叶子 / 根内部节点分裂换根的瞬间，可能有线程已经按旧根 ID `FetchPage` 并阻塞在旧根页锁上。`FindLeafPage` 在拿到根页锁后，于 `root_latch_` 内复核 `root_page_id_` 是否仍等于本次根 ID（根代际校验）；若已换根则释放旧页并按新根重试；根塌缩为空时返回 `nullptr`，由 `Insert/Remove/GetValue` 放弃本轮或重试。由于复核通过后当前线程持有根页写锁，换根操作必须等待该锁，因此复核通过后根不会再被换掉。
- 本实现**没有使用保护整棵树的全局锁**；并发控制由页面读写锁与根 ID 互斥量完成。

## 3. 测试结果

原文见 `docs/` 下日志。

| 测试目标 | 用例 | 结果 |
| --- | --- | --- |
| `b_plus_tree_insert_test` | InsertTest1 / InsertTest2 / ScaleTestC1（池=5，9999 条） | 3/3 PASSED |
| `b_plus_tree_concurrent_test` | InsertTest1 / InsertTest2 / DeleteTest1 / DeleteTest2 / MixTest | 5/5 PASSED；修复后连续 10 轮全部通过 |
| `b_plus_tree_delete_test` | 骨架用例默认 `DISABLED_` | 0 启用，2 禁用 |

> `b_plus_tree_sequential_scale_test` 在当前骨架中没有对应构建目标，未运行。

实拍截图（WSL 终端，`echo $?` 返回 0）：

![插入与并发测试](../screenshots/real-01-insert-and-concurrent.png)

![并发测试连续多轮](../screenshots/real-02-concurrent-repeats.png)

![删除测试（骨架用例默认禁用）](../screenshots/real-03-delete-disabled.png)

## 4. 已知限制与可优化点

1. 写路径当前采用“全程持有祖先写锁”的保守策略，正确性优先；可按教程的“子节点安全后提前释放祖先锁”进一步提升并发度。
2. 删除合并 / 重分布时对兄弟页、被迁移子页的访问目前依赖父页写锁串行化，未单独对兄弟页再加临时写锁；在更激进的提前释放策略下需要补齐兄弟页 latch 与删除页延迟回收（先入 `deleted_page_set`、祖先锁释放后再 `DeletePage`）。
3. 内部页 / 叶子页查找为线性扫描，可改为二分查找降低单次下行开销。

## 5. 改动范围

相对骨架的完整 diff 见 `docs/changes.patch`，涉及 9 个头 / 源文件；临时调试测试文件未纳入交付目录。
