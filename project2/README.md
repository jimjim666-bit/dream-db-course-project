# Project 2 — B+ Tree Index

对应 Tutorial for Project2 的四个 Task：页面类、单线程增删查、索引迭代器、并发索引。

详细说明见 [`project2-bplus-tree/README.md`](project2-bplus-tree/README.md)，代码与运行截图见根目录
[`Project2_代码与运行截图.docx`](../Project2_代码与运行截图.docx)，测试截图见
`project2-bplus-tree/screenshots/`。

## 测试结果

| 测试 | 结果 |
| --- | --- |
| `b_plus_tree_insert_test`（3 用例，含 ScaleTestC1） | 全部通过 |
| `b_plus_tree_concurrent_test`（5 用例） | 全部通过，连跑 20 轮稳定 |
| `b_plus_tree_delete_test`（2 个 DISABLED 用例） | 加 `--gtest_also_run_disabled_tests` 后全部通过 |
| `b_plus_tree_contention_test` | 通过 |

并发控制为纯页面级 latch crabbing，未使用保护整棵树的全局锁。
