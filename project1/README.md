# 数据库系统原理课程大作业

本仓库收录课程 Project 的实现代码、设计说明与验证记录。

## 目录

| 目录 | 内容 |
| --- | --- |
| [`project1-buffer-pool/`](project1-buffer-pool/) | Project #1 缓冲池：可扩展哈希表、LRU-K 置换器、缓冲池管理器 |

每个 Project 目录的结构一致：

```
projectN-xxx/
├── README.md          设计说明与验证结果
├── src/               需要提交的源文件（相对路径与 bustub_initial/src 一致）
├── tests/             自己补充的测试
└── docs/              验证日志、改动补丁、详细报告
```

## Project #1 速览

| 项目 | 结果 |
| --- | --- |
| 官方测试 | `extendible_hash_table_test` 12/12、`lru_k_replacer_test` 4/4、`buffer_pool_manager_instance_test` 13/13 |
| 补充测试 | `tests/extra_test.cpp` 9/9（同一套测试跑原始骨架版本会挂 3 个） |
| 代码风格 | `clang-format` / `cpplint` / `clang-tidy` 全 0 告警 |

详见 [project1-buffer-pool/README.md](project1-buffer-pool/README.md)，或直接看
[docs/report.md](project1-buffer-pool/docs/report.md)（逐条缺陷分析与修复说明）。

## 构建环境

Linux（Ubuntu 20.04/22.04 或 WSL2），g++ ≥ 8 或 clang ≥ 11，cmake ≥ 3.20。
课程提供的 `bustub_initial` 暂不支持在 Windows 上用 MSVC 直接编译。

```bash
cd bustub_initial && mkdir -p build && cd build
cmake -DCMAKE_BUILD_TYPE=Debug ..
make -j"$(nproc)"
```

把 `project1-buffer-pool/src/` 里的文件按相对路径覆盖到 `bustub_initial/src/` 即可编译本项目。