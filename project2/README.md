# Project 2 — B+ Tree Index

对应 Tutorial for Project2 的四个 Task：页面类、单线程增删查、索引迭代器、并发索引。

详细说明见 [`project2-bplus-tree/README.md`](project2-bplus-tree/README.md)，实现报告见
[`project2-bplus-tree/docs/report.md`](project2-bplus-tree/docs/report.md)，
测试日志与截图见 `project2-bplus-tree/docs/` 与 `project2-bplus-tree/screenshots/`。

## 测试结果

| 测试 | 结果 |
| --- | --- |
| `b_plus_tree_insert_test`（3 用例，含 ScaleTestC1） | 全部通过 |
| `b_plus_tree_concurrent_test`（5 用例） | 全部通过 |
| `b_plus_tree_delete_test` | 骨架用例默认 DISABLED，无启用用例 |

> 已知限制：并发写操作当前由树级兜底互斥量串行化，与教程“禁止全局锁”的要求尚有差距，
> 页面级 latch crabbing 的残留竞态与后续改法已在报告第 4 节说明。
