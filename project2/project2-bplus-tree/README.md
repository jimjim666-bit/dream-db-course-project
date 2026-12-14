# Project 2 — B+ Tree Index（Bustub / CMU 15-445 Fall 2022）

在 Bustub 骨架上实现的 B+ 树索引，对应课程 Tutorial for Project2.pdf 的四个 Task：

| 检查点 | Task | 内容 | 主要文件 |
| --- | --- | --- | --- |
| Checkpoint 1 | Task 1 | B+Tree Pages：父页 / 内部页 / 叶子页的 Getter/Setter、查找、插入、删除、半页迁移 | `src/storage/page/b_plus_tree_page.cpp`、`b_plus_tree_internal_page.*`、`b_plus_tree_leaf_page.*` |
| Checkpoint 1 | Task 2 | 单线程插入、删除、单点查询；满页分裂、半满合并/重分配；根页号持久化到 header page | `src/storage/index/b_plus_tree.*` |
| Checkpoint 2 | Task 3 | 索引迭代器：`isEnd`、`operator++`、`operator*`、`operator==`、`operator!=`，叶子链表翻页 | `src/storage/index/index_iterator.*` |
| Checkpoint 2 | Task 4 | 并发索引：页面读写锁（latch crabbing）、事务 page_set 跟踪持锁页、根页号保护 | `src/storage/index/b_plus_tree.*` |

## 目录结构

```
project2-bplus-tree/
├── README.md
├── src/                          # 提交到骨架 src/ 下的源码（保留相对路径）
│   ├── include/storage/index/
│   ├── include/storage/page/
│   ├── storage/index/
│   └── storage/page/
├── tests/                        # 本次用到的官方测试用例副本
├── docs/
│   ├── report.md                 # 实现说明、任务对照、测试结果与已知问题
│   ├── changes.patch             # 相对骨架的全部改动补丁
│   ├── insert_test.log           # 单线程插入测试输出
│   ├── concurrent_test.log       # 并发测试输出
│   └── delete_test.log           # 删除测试输出（骨架内用例默认 DISABLED）
└── screenshots/                  # 测试运行截图
```

## 构建与测试（WSL / Linux）

```bash
mkdir build && cd build
cmake ..
make b_plus_tree_insert_test -j4
make b_plus_tree_concurrent_test -j4
make b_plus_tree_delete_test -j4

./test/b_plus_tree_insert_test
./test/b_plus_tree_concurrent_test
./test/b_plus_tree_delete_test
```

> 说明：骨架中未提供 `b_plus_tree_sequential_scale_test` 目标；`b_plus_tree_delete_test` 的用例在骨架源码里默认以 `DISABLED_` 前缀禁用，因此运行结果为 0 个启用用例。

## 当前测试结果

| 测试 | 用例数 | 结果 |
| --- | --- | --- |
| `b_plus_tree_insert_test` | 3 | 全部 OK（含缓冲池=5、9999 条的 ScaleTestC1） |
| `b_plus_tree_concurrent_test` | 5 | 全部 OK（InsertTest1/2、DeleteTest1/2、MixTest） |
| `b_plus_tree_delete_test` | 0 启用（2 禁用） | 骨架默认禁用，无启用用例 |

## 已知限制（务必先读 `docs/report.md`）

Task 4 的页面级 latch crabbing 骨架已就位（搜索走读锁、写操作走写锁、page_set 跟踪、根页号互斥保护）。
但根叶子首次分裂换根场景下仍残留一处过期访问竞态；为让并发用例稳定通过，当前在 `Insert/Remove` 外层临时加了一把树级互斥量 `op_latch_` 兜底。
**该兜底属于全局锁，与 PDF「不得使用全局范围锁保护数据结构」的要求相悖，仅作为临时过渡，正式提交前需要移除并改用纯页面级 crabbing。** 详见报告「已知问题与后续工作」。
