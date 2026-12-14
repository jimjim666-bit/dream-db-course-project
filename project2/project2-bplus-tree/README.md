# Project 2 — B+ Tree Index（正确并发实现）

源码目录结构与 `dreamdb2` 一致，可直接覆盖到 Bustub 骨架的 `src/` 下。

## 相对两版旧代码的关键修复

1. **纯页面级 latch crabbing（无全局锁）**
   - 写下降时，子页加 W latch 后再判断是否 safe：
     - Insert：`size + 1 < max_size`；
     - Delete：`size > min_size`（叶子/内部统一）。
   - safe 时释放所有祖先页的 W latch 与 pin，只保留当前子页；不安全时保留整条祖先路径供分裂/合并使用。
   - 不再使用 `op_latch_`，也不会从根一路独占写锁。

2. **根页换根竞态（根叶子首次分裂 / 根塌缩）**
   - `FindLeafPage`（以及 `Begin()`）在拿到根页 latch 之后，重新在 `root_latch_` 下校验 `root_page_id_ == root_id`。
   - 不一致说明在读根与加锁之间根已被替换/删除，释放旧页并重新从新根下降。持有根页 latch 期间任何换根都需要同一把根页 W latch，因此校验通过后路径稳定。
   - 根页号的所有修改与 `UpdateRootPageId` 统一在 `root_latch_` 下完成；空树创建根时也在同一临界区内更新 header。

3. **删除重平衡**
   - 兄弟页/子页改写前补齐 W latch（`FetchChildForRewrite` 避免对 held 中已持锁页重复加锁）。
   - 修复叶子/内部 `Redistribute` 的 parent separator 更新：
     - 右借/左借后 parent 分隔键使用对应子树的最小 key（`KeyAt(0)` / 被借出 child 的 `KeyAt(last)`）。
   - 合并条件改为 `node_size + sibling_size < max_size`，避免产生 `size == max_size` 的非法节点。
   - 处理 `internal_max_size` 较小时出现的单子节点链：空节点直接从 parent 移除并向上传播下溢；根 internal 为 size 0/1 时正确清空或塌缩。
   - `DropPage` 在页仍被本线程 pin/latch 时先解锁、unpin，再 `DeletePage`。

4. **迭代器**
   - `Begin()` / `Begin(key)` 将叶子的 R latch + pin 所有权整体转交给 `IndexIterator`，构造/析构/`++` 成对释放。
   - `Begin(key)` 返回第一个 `>= key` 的条目，必要时沿叶子链表翻到下一页。

5. **header / 空树复用**
   - 树删空后重新插入使用 `UpdateRootPageId(0)` 更新已有 record，不再重复 `InsertRecord`。

## 验证结果（Bustub 骨架 + Project1 BPM，WSL g++/ASAN）

- `b_plus_tree_concurrent_test`：5/5 通过（连跑 3 轮）。
- `b_plus_tree_insert_test`：3/3 通过（含 `ScaleTestC1` 删空后重建）。
- `b_plus_tree_contention_test`：通过。
- 额外压力测试（`leaf_max/internal_max` = 5/5、4/4、3/3）：随机顺序增删、并发增删重插、并发删空、根频繁分裂/塌缩，全部通过。
